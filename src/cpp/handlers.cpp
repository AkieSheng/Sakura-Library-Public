#include "handlers.hpp"
#include "admin_routes.hpp"
#include "autotag_routes.hpp"
#include "image_ops.hpp"
#include "paths.hpp"
#include "review_routes.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace sakura::api {

static std::string normalize_email_domain(std::string domain) {
    domain = core::to_lower_ascii(sakura::util::trim(std::move(domain)));
    while (!domain.empty() && domain.back() == '.') domain.pop_back();
    return domain;
}

static std::string email_provider_family(const std::string& domain) {
    const std::string d = normalize_email_domain(domain);
    if (d.empty()) return "";
    if (d == "qq.com" || d == "foxmail.com") return "qq";
    if (d == "163.com" || d == "126.com" || d == "yeah.net") return "netease";
    if (d == "gmail.com" || d == "googlemail.com") return "google";
    if (d == "outlook.com" || d == "hotmail.com" || d == "live.com" || d == "msn.com" ||
        d.ends_with(".protection.outlook.com")) return "microsoft";
    return d;
}

static bool webhook_dkim_aligned(const std::string& lower_header, const json& body, bool dkim_pass) {
    if (!dkim_pass || lower_header.empty()) return false;
    const auto at = lower_header.rfind('@');
    if (at == std::string::npos || at + 1 >= lower_header.size()) return false;
    const std::string hdr_dom = normalize_email_domain(lower_header.substr(at + 1));
    const std::string hdr_family = email_provider_family(hdr_dom);
    // 严格要求载荷附带 dkimDomains 数组并在服务端独立校验域对齐，不再信任无域名的布尔标志。
    auto it = body.find("dkimDomains");
    if (it == body.end() || !it->is_array()) return false;
    for (const auto& item : *it) {
        if (!item.is_string()) continue;
        const std::string sign_dom = normalize_email_domain(item.get<std::string>());
        if (!sign_dom.empty() && (sign_dom == hdr_dom || email_provider_family(sign_dom) == hdr_family)) {
            return true;
        }
    }
    return false;
}

static bool is_cross_site_origin(const http::Request& req) {
    const std::string fetch_site = core::to_lower_ascii(req.header("sec-fetch-site"));
    if (fetch_site == "cross-site") return true;
    std::string origin = req.header("origin");
    if (origin.empty()) return false;
    if (core::to_lower_ascii(origin) == "null") return true;
    auto sep = origin.find("://");
    if (sep == std::string::npos) return true;
    std::string origin_host = origin.substr(sep + 3);
    auto slash = origin_host.find('/');
    if (slash != std::string::npos) origin_host = origin_host.substr(0, slash);
    std::string req_host = req.header("host");
    if (req_host.empty()) return true;
    return core::to_lower_ascii(origin_host) != core::to_lower_ascii(req_host);
}

Router::Router(core::Store& store) : store_(store) {}

bool Router::is_native_client_request(const http::Request& req) {
    const std::string tag = core::to_lower_ascii(sakura::util::trim(req.header("x-sakura-client")));
    return tag.size() > 4 && tag.starts_with("kmp-");
}

// 防 HttpOnly Cookie 降级导出：仅在原生客户端且未附带浏览器禁止伪造的 Sec-Fetch-Site 与对应 Cookie 时回传明文令牌。
// 约束：不拦截 Sec-Fetch-Mode，避免误伤非浏览器 HTTP 客户端（如 Node undici fetch 默认附带 sec-fetch-mode: cors）。
bool Router::should_echo_native_token(const http::Request& req, std::string_view cookie_name) {
    if (!is_native_client_request(req)) return false;
    if (!req.header("sec-fetch-site").empty()) return false;
    if (!cookie_name.empty() && !sakura::util::trim(req.cookie(std::string(cookie_name))).empty()) return false;
    return true;
}

std::string Router::extract_bearer_token(const http::Request& req) {
    const std::string auth = sakura::util::trim(req.header("authorization"));
    if (auth.size() <= 7) return "";
    if (core::to_lower_ascii(auth.substr(0, 7)) != "bearer ") return "";
    return sakura::util::trim(auth.substr(7));
}

std::string Router::extract_user_token(const http::Request& req) {
    if (auto tok = sakura::util::trim(req.cookie("sakura_user")); !tok.empty()) return tok;
    return extract_bearer_token(req);
}

std::string Router::extract_site_unlock_token(const http::Request& req) {
    if (auto tok = sakura::util::trim(req.cookie("sakura_site_unlock")); !tok.empty()) return tok;
    return sakura::util::trim(req.header("x-sakura-site-unlock"));
}

std::string Router::extract_vault_token(const http::Request& req) {
    if (auto tok = sakura::util::trim(req.cookie("sakura_vault")); !tok.empty()) return tok;
    return sakura::util::trim(req.header("x-sakura-vault"));
}

Router::Identity Router::resolve_identity(const http::Request& req) {
    Identity id;
    std::string base_key;
    std::string user_key;
    std::string site_ver;
    std::unordered_map<std::string, std::string> lock_versions;
    std::unordered_map<std::string, std::pair<std::string, std::string>> lock_hash_versions;
    {
        std::shared_lock lk(store_.mutex());
        base_key = store_.admin_.session_key;
        user_key = effective_user_signing_key(store_.admin_);
        site_ver = store_.settings_.site_access_version;
        for (const auto& lock : store_.folder_locks_) {
            const auto lkey = core::to_lower_ascii(lock.folder);
            lock_versions[lkey] = lock.version;
            lock_hash_versions[crypto::sha256_hex(lkey).substr(0, 16)] = {lkey, lock.version};
        }
    }
    int64_t now = unix_now();

    auto atok = req.cookie("sakura_session");
    auto utok = extract_user_token(req);
    if (!atok.empty() || !utok.empty()) {
        std::lock_guard guard(auth_mutex_);
        if (!atok.empty() && admin_revoked_.contains(atok)) atok.clear();
        if (!utok.empty() && user_revoked_.contains(utok)) utok.clear();
    }
    if (!atok.empty()) {
        std::string payload;
        if (crypto::verify_token(base_key, atok, payload)) {
            const auto j = json::parse(payload, nullptr, false);
            if (j.is_object()) {
                const auto exp_it = j.find("exp");
                const int64_t exp = (exp_it != j.end() && exp_it->is_number_integer()) ? exp_it->get<int64_t>() : 0;
                if (string_field(j, "role") == "admin" && exp > now) {
                    id.is_admin = true;
                    id.admin_exp = exp;
                    id.admin_csrf = string_field(j, "csrf");
                }
            }
        }
    }

    if (!utok.empty()) {
        std::string payload;
        if (crypto::verify_token(user_key, utok, payload)) {
            const auto j = json::parse(payload, nullptr, false);
            if (j.is_object()) {
                const auto exp_it = j.find("exp");
                const int64_t exp = (exp_it != j.end() && exp_it->is_number_integer()) ? exp_it->get<int64_t>() : 0;
                if (string_field(j, "role") == "user" && exp > now) {
                    const std::string uid = string_field(j, "uid");
                    std::shared_lock lk(store_.mutex());
                    if (const auto* u = store_.find_user_locked(uid);
                        u && !u->banned && u->salt == string_field(j, "version")) {
                        id.user_id = u->id;
                        id.username = u->username;
                        id.user_salt = u->salt;
                        id.user_sid = string_field(j, "sid");
                        const auto hv_it = j.find("hv");
                        id.human_verified = (hv_it != j.end() && hv_it->is_boolean()) ? hv_it->get<bool>() : true;
                    }
                }
            }
        }
    }
    std::string verified_stok;
    std::string verified_vtok;
    if (id.is_admin) {
        id.site_unlocked = true;
    } else if (!site_ver.empty()) {
        const auto stok = extract_site_unlock_token(req);
        if (!stok.empty()) {
            std::string payload;
            if (crypto::verify_token(user_key, stok, payload)) {
                const auto j = json::parse(payload, nullptr, false);
                if (j.is_object()) {
                    const auto exp_it = j.find("exp");
                    const int64_t exp = (exp_it != j.end() && exp_it->is_number_integer()) ? exp_it->get<int64_t>() : 0;
                    if (string_field(j, "role") == "site_unlock" && exp > now && string_field(j, "ver") == site_ver) {
                        id.site_unlocked = true;
                        verified_stok = stok;
                        const auto sid = string_field(j, "sid");
                        if (!sid.empty()) id.unlock_sid = sid;
                    }
                }
            }
        }
    }

    if (!lock_versions.empty()) {
        const auto vtok = extract_vault_token(req);
        if (!vtok.empty()) {
            std::string payload;
            if (crypto::verify_token(user_key, vtok, payload)) {
                const auto j = json::parse(payload, nullptr, false);
                if (j.is_object()) {
                    const auto exp_it = j.find("exp");
                    const int64_t exp = (exp_it != j.end() && exp_it->is_number_integer()) ? exp_it->get<int64_t>() : 0;
                    const auto locks_it = j.find("locks");
                    if (string_field(j, "role") == "vault" && exp > now && locks_it != j.end()) {
                        const auto sid = string_field(j, "sid");
                        const size_t before_count = id.unlocked_folders.size();
                        const auto record_unlocked = [&](const std::string& lkey) {
                            if (id.unlocked_folders.insert(lkey).second) {
                                id.unlocked_folder_order.push_back(lkey);
                            }
                        };
                        if (locks_it->is_array()) {
                            size_t count = 0;
                            for (const auto& pair : *locks_it) {
                                if (count >= 32) break;
                                if (!pair.is_array() || pair.size() != 2 || !pair[0].is_string() || !pair[1].is_string()) continue;
                                ++count;
                                const auto hit = lock_hash_versions.find(pair[0].get<std::string>());
                                if (hit != lock_hash_versions.end() && !hit->second.second.empty() &&
                                    hit->second.second == pair[1].get<std::string>()) {
                                    record_unlocked(hit->second.first);
                                }
                            }
                        } else if (locks_it->is_object()) {
                            size_t count = 0;
                            for (auto it = locks_it->begin(); it != locks_it->end() && count < 32; ++it, ++count) {
                                if (!it.value().is_string()) continue;
                                const auto vit = lock_versions.find(core::to_lower_ascii(it.key()));
                                if (vit != lock_versions.end() && !vit->second.empty() && vit->second == it.value().get<std::string>()) {
                                    record_unlocked(vit->first);
                                }
                            }
                        }
                        if (id.unlocked_folders.size() > before_count) {
                            verified_vtok = vtok;
                            if (id.unlock_sid.empty() && !sid.empty()) id.unlock_sid = sid;
                        }
                    }
                }
            }
        }
    }
    // 兼容历史解锁 Cookie（无 sid 字段）：仅使用已验签通过的令牌稳定派生不透明会话标识。
    if (!id.is_admin && id.user_id.empty() && id.unlock_sid.empty() &&
        (id.site_unlocked || !id.unlocked_folders.empty())) {
        id.unlock_sid = crypto::sha256_hex(verified_stok + "|" + verified_vtok).substr(0, 32);
    }
    return id;
}

static std::string mask_ip_for_log(const std::string& ip) {
    if (const auto dot = ip.rfind('.'); dot != std::string::npos) {
        return ip.substr(0, dot + 1) + "x";
    }
    if (const auto colon = ip.find(':'); colon != std::string::npos) {
        const auto second = ip.find(':', colon + 1);
        return ip.substr(0, second == std::string::npos ? colon + 1 : second + 1) + "x";
    }
    return "masked";
}

static std::string media_signing_subkey(const std::string& user_key) {
    return crypto::sha256_hex("media-url-v1|" + user_key);
}

std::string Router::media_session_fp(const Identity& id) const {
    if (!id.user_id.empty()) {
        const std::string binding = !id.user_sid.empty()
            ? id.user_sid
            : crypto::sha256_hex(id.user_salt).substr(0, 12);
        return "u:" + id.user_id + ":" + binding;
    }
    if (!id.unlock_sid.empty()) {
        return "v:" + id.unlock_sid;
    }
    return "";
}

void Router::sign_card_urls_locked(json& card, const Identity& id, bool site_locked, const std::string& sign_key) const {
    if (id.is_admin || !card.is_object()) return;
    const auto id_it = card.find("id");
    if (id_it == card.end() || !id_it->is_string()) return;
    const std::string img_id = id_it->get<std::string>();
    if (img_id.empty() || img_id.find('|') != std::string::npos) return;

    const std::string folder = string_field(card, "folder");
    const bool visible = !card.contains("visible") || !card["visible"].is_boolean() || card["visible"].get<bool>();
    bool has_category = false;
    if (const auto tags_it = card.find("tags"); tags_it != card.end() && tags_it->is_array()) {
        for (const auto& t : *tags_it) {
            if (t.is_string() && core::is_display_category_tag(t.get<std::string>())) {
                has_category = true;
                break;
            }
        }
    }
    const bool is_restricted = site_locked || !visible || has_category || store_.is_folder_locked_locked(folder);
    if (!is_restricted) return;

    const std::string fp = media_session_fp(id);
    if (fp.empty()) return;
    const int64_t exp = unix_now() + 1800;
    const std::string sig = crypto::hmac_sha256_base64url(
        media_signing_subkey(sign_key),
        "media-url-v1|" + img_id + "|" + fp + "|" + std::to_string(exp)).substr(0, 22);
    const std::string q = "?exp=" + std::to_string(exp) + "&sig=" + sig;
    card["mediaExp"] = exp;
    card["mediaSig"] = sig;
    if (store_.settings_.encrypt_restricted_media) card["mediaEnc"] = true;
    for (const char* key : {"thumb", "medium", "small", "full"}) {
        if (auto it = card.find(key); it != card.end() && it->is_string()) {
            const auto val = it->get<std::string>();
            if (val.find('?') == std::string::npos) *it = val + q;
        }
    }
}

void Router::sign_cards_array(json& items, const Identity& id) const {
    if (id.is_admin || !items.is_array() || items.empty()) return;
    std::shared_lock lk(store_.mutex());
    const bool site_locked = store_.is_site_locked_locked();
    const std::string sign_key = effective_user_signing_key(store_.admin_);
    for (auto& card : items) {
        sign_card_urls_locked(card, id, site_locked, sign_key);
    }
}

bool Router::verify_media_signature(const http::Request& req, const Identity& id,
                                    const std::string& img_id, const std::string& sign_key) const {
    if (img_id.empty() || img_id.find('|') != std::string::npos) return false;
    const std::string exp_str = req.query_param("exp");
    const std::string sig = req.query_param("sig");
    if (exp_str.empty() || sig.size() != 22) return false;
    const uint64_t exp = sakura::util::parse_u64(exp_str, 0);
    if (exp == 0 || exp_str != std::to_string(exp)) return false;
    const uint64_t now = static_cast<uint64_t>(std::max<int64_t>(0, unix_now()));
    if (exp < now || exp > now + 1860) return false;
    const std::string fp = media_session_fp(id);
    if (fp.empty()) return false;
    const std::string expected = crypto::hmac_sha256_base64url(
        media_signing_subkey(sign_key),
        "media-url-v1|" + img_id + "|" + fp + "|" + exp_str).substr(0, 22);
    return crypto::constant_time_eq(sig, expected);
}

bool Router::encrypt_media_file_to_response(const http::Request& req, http::Response& resp,
                                            const Identity& id, const std::string& sign_key,
                                            const std::string& file_path, const std::string& orig_mime) const {
    const auto fs_path = path_from_utf8(file_path);
    std::error_code ec;
    const auto fsize = fs::file_size(fs_path, ec);
    if (ec || fsize > 64ULL * 1024 * 1024) {
        resp.file_path.clear();
        err_json(resp, 500, "加密响应读取失败");
        return false;
    }
    const auto file_len = static_cast<size_t>(fsize);
    if (req.method == "HEAD") {
        resp.file_path.clear();
        resp.body.clear();
        resp.head_content_length = static_cast<int64_t>(32 + file_len);
        resp.status = 200;
        resp.content_type = "application/octet-stream";
        resp.set_header("X-Sakura-Enc", "aes-256-gcm-v1");
        resp.set_header("X-Sakura-Mime", orig_mime);
        resp.set_header("Accept-Ranges", "none");
        resp.set_header("Cache-Control", "private, no-store");
        return true;
    }
    std::ifstream in(fs_path, std::ios::binary);
    if (!in) {
        resp.file_path.clear();
        err_json(resp, 500, "加密响应读取失败");
        return false;
    }
    // 单次分配并原地 AES-256-GCM 加密，避免 3 倍内存峰值：[4B "SKG1"][12B IV][密文][16B tag]。
    std::string body(4 + 12 + file_len + 16, '\0');
    if (file_len > 0 && !in.read(body.data() + 16, static_cast<std::streamsize>(file_len))) {
        resp.file_path.clear();
        err_json(resp, 500, "加密响应读取失败");
        return false;
    }
    const auto enc_key = crypto::sha256_bytes("media-enc-v1|" + sign_key + "|" + media_session_fp(id));
    uint8_t* iv_ptr = reinterpret_cast<uint8_t*>(body.data() + 4);
    uint8_t* ct_ptr = reinterpret_cast<uint8_t*>(body.data() + 16);
    uint8_t* tag_ptr = reinterpret_cast<uint8_t*>(body.data() + 16 + file_len);
    if (!crypto::aes256_gcm_encrypt_inplace(enc_key, ct_ptr, file_len, iv_ptr, tag_ptr)) {
        resp.file_path.clear();
        err_json(resp, 500, "加密响应生成失败");
        return false;
    }
    body.replace(0, 4, "SKG1", 4);
    resp.file_path.clear();
    resp.status = 200;
    resp.content_type = "application/octet-stream";
    resp.body = std::move(body);
    resp.set_header("X-Sakura-Enc", "aes-256-gcm-v1");
    resp.set_header("X-Sakura-Mime", orig_mime);
    resp.set_header("Accept-Ranges", "none");
    resp.set_header("Cache-Control", "private, no-store");
    return true;
}

bool Router::enforce_restricted_media_quota(const http::Request& req, http::Response& resp,
                                            const Identity& id, std::string_view kind) {
    if (id.is_admin) return true;
    const std::string ip = resolved_client_ip(req);
    const std::string ip_bucket = http::normalize_ip_bucket(ip);
    const std::string subject = !id.user_id.empty()
        ? ("u:" + id.user_id)
        : (!id.unlock_sid.empty() ? ("v:" + id.unlock_sid) : "anon");
    const std::string bucket_base = "rm:" + std::string(kind) + ":" + subject + ":" + ip_bucket;
    int retry = 0;
    bool allowed = true;
    if (kind == "thumb") {
        allowed = media_limiter_.allow(bucket_base + ":60", 180, 60, retry);
        if (allowed && !id.user_id.empty()) {
            int acc_retry = 0;
            allowed = media_limiter_.allow("rm_acc:thumb:" + id.user_id, 240, 60, acc_retry);
            retry = std::max(retry, acc_retry);
        } else if (allowed && id.user_id.empty()) {
            int ip_retry = 0;
            allowed = media_limiter_.allow("rm_ip:thumb:" + ip_bucket, 360, 60, ip_retry);
            retry = std::max(retry, ip_retry);
        }
    } else if (kind == "full") {
        int retry_long = 0;
        allowed = media_limiter_.allow(bucket_base + ":600", 120, 600, retry_long) &&
                  media_limiter_.allow(bucket_base + ":60", 30, 60, retry);
        retry = std::max(retry, retry_long);
        if (allowed && !id.user_id.empty()) {
            int acc_retry = 0;
            allowed = media_limiter_.allow("rm_acc:full:" + id.user_id, 40, 60, acc_retry);
            retry = std::max(retry, acc_retry);
        }
    } else {
        allowed = media_limiter_.allow(bucket_base + ":60", 60, 60, retry);
    }
    if (allowed) return true;
    retry = std::max(1, retry);
    resp.set_header("Retry-After", std::to_string(retry));
    ok_json(resp, {{"error", "访问受限内容过于频繁，请稍后再试"}, {"quotaExceeded", true}}, 429);
    int log_retry = 0;
    if (media_limiter_.allow("rm_log:" + subject + ":" + ip_bucket, 1, 10, log_retry)) {
        const std::string safe_subject = !id.user_id.empty()
            ? ("u:" + id.user_id.substr(0, std::min<size_t>(8, id.user_id.size())))
            : (!id.unlock_sid.empty() ? "vault" : "anon");
        std::cerr << "[security] restricted-media quota exceeded subject=" << safe_subject
                  << " ip=" << mask_ip_for_log(ip)
                  << " kind=" << kind
                  << " retry=" << retry << "s\n";
    }
    return false;
}

void Router::resolve_rating(const Identity& id, bool& unrestricted, std::unordered_set<std::string>& allowed) {
    unrestricted = false;
    allowed.clear();
    std::shared_lock lk(store_.mutex());
    if (id.is_admin) {
        if (!store_.admin_.has_rating_tags) {
            unrestricted = true;
            return;
        }
        for (const auto& t : core::normalize_rating_selection(store_.admin_.rating_tags, false, true)) {
            allowed.insert(core::to_lower_ascii(t));
        }
        return;
    }
    if (id.user_id.empty()) {
        allowed.insert("all_ages");
        return;
    }
    if (const auto* u = store_.find_user_locked(id.user_id)) {
        for (const auto& t : core::normalize_rating_selection(u->rating_tags, !u->has_rating_scope, u->rating_unlocked)) {
            allowed.insert(core::to_lower_ascii(t));
        }
    }
}

bool Router::require_admin(const http::Request& req, http::Response& resp, Identity& id, bool check_csrf) {
    if (!id.is_admin) {
        json error = {{"error", "需要管理员登录"}};
        if (!req.cookie("sakura_session").empty()) error["sessionLost"] = true;
        ok_json(resp, error, 401);
        return false;
    }
    if (check_csrf && req.method != "GET" && req.method != "HEAD") {
        std::string hdr = req.header("x-csrf-token");
        if (hdr.empty() || !crypto::constant_time_eq(hdr, id.admin_csrf)) {
            err_json(resp, 403, "CSRF 校验失败，请刷新页面重试");
            return false;
        }
    }
    return true;
}

bool Router::require_user(http::Response& resp, const Identity& id, bool allow_unverified) {
    if (id.user_id.empty()) {
        err_json(resp, 401, "请先登录", true);
        return false;
    }
    if (!allow_unverified && !id.human_verified) {
        ok_json(resp, {
            {"error", "检测到当前网络为机房或广播 IP，请先完成人机验证"},
            {"needHumanVerify", true},
        }, 403);
        return false;
    }
    return true;
}

void Router::dispatch(const http::Request& req, http::Response& resp) {
    // Cloudflare Email Worker 反向收信校验回调（256-bit HMAC-SHA256 + 300s 重放窗口，验签失败隐身返回 404）
    if (req.path == "/api/internal/email-verify-webhook" && req.method == "POST") {
        const std::string secret = env_str("SAKURA_EMAIL_WEBHOOK_SECRET", "");
        const std::string ts_str = req.header("x-sakura-mail-timestamp");
        const std::string sig = req.header("x-sakura-mail-signature");
        if (secret.empty() || ts_str.empty() || sig.empty()) {
            resp.text(404, "Not Found");
            return;
        }
        int64_t ts = 0;
        try { ts = std::stoll(ts_str); } catch (...) { resp.text(404, "Not Found"); return; }
        if (std::abs(unix_now() - ts) > 300) {
            resp.text(404, "Not Found");
            return;
        }
        const std::string expected = crypto::hmac_sha256_base64url(secret, ts_str + "." + req.body);
        if (!crypto::constant_time_eq(sig, expected)) {
            resp.text(404, "Not Found");
            return;
        }
        auto body = parse_json_body(req);
        const std::string from = body.value("from", "");
        const std::string header_from = body.value("headerFrom", "");
        const std::string envelope_from = body.value("envelopeFrom", "");
        const std::string code = body.value("code", "");
        const bool spf_pass = body.value("spfPass", false);
        const bool dkim_pass = body.value("dkimPass", false);
        const bool dmarc_pass = body.value("dmarcPass", false);
        const std::string lower_header = core::to_lower_ascii(header_from);
        const std::string lower_envelope = core::to_lower_ascii(envelope_from);
        const bool dkim_aligned = webhook_dkim_aligned(lower_header, body, dkim_pass);
        bool matched = false;
        std::string primary;
        // 仅在 DMARC 通过（或 DKIM 签名域已与头地址对齐且信封与头地址完全一致）时采信 headerFrom；
        // SPF 通过只用于确认精确匹配的 envelopeFrom，禁止交叉套用到不同的 headerFrom。
        const bool header_trusted = !lower_header.empty() &&
                                    (dmarc_pass || (dkim_aligned && !lower_envelope.empty() && lower_envelope == lower_header));
        if (header_trusted) {
            primary = header_from;
            matched = email_verify_mgr_.confirm_webhook(header_from, code, true);
        }
        if (!matched && spf_pass && !lower_envelope.empty()) {
            if (primary.empty()) primary = envelope_from;
            matched = email_verify_mgr_.confirm_webhook(envelope_from, code, true);
        }
        std::string domain = "unknown";
        if (primary.empty()) primary = from;
        if (auto at = primary.find('@'); at != std::string::npos && at + 1 < primary.size()) {
            domain = primary.substr(at + 1);
        }
        std::cerr << "[sakura-mail] webhook matched=" << (matched ? 1 : 0)
                  << " domain=" << domain
                  << " spf=" << (spf_pass ? 1 : 0)
                  << " dkim=" << (dkim_pass ? 1 : 0)
                  << " dmarc=" << (dmarc_pass ? 1 : 0)
                  << " cc=" << (trusted_cf_country(req).empty() ? "-" : trusted_cf_country(req))
                  << '\n';
        ok_json(resp, {{"ok", true}, {"matched", matched}});
        return;
    }

    // 防跨站写请求伪造（Origin 与 Host 不匹配直接拦截）
    const bool is_write = req.method == "POST" || req.method == "PUT" ||
                          req.method == "DELETE" || req.method == "PATCH";
    if (is_write && is_cross_site_origin(req)) {
        err_json(resp, 403, "禁止跨站提交请求");
        return;
    }

    // 路径遍历拦截（/api/ 与媒体路由不允许出现 .. 段）
    if ((req.path.rfind("/api/", 0) == 0 || req.path.rfind("/img/", 0) == 0 || req.path.rfind("/bg/", 0) == 0) &&
        req.path.find("..") != std::string::npos) {
        err_json(resp, 400, "非法路径");
        return;
    }

    // 可选严格 IP 指纹突变重验（默认关闭，仅在显式开启 SAKURA_STRICT_IP_FP=1 时生效）：
    // 移动端代理自动分流/WARP/Private Relay 经常切换出口国家，默认开启会导致反复清 cf_clearance 重验。
    if (env_enabled("SAKURA_STRICT_IP_FP", false) &&
        !req.header("cf-ray").empty() &&
        req.path != "/api/health" &&
        req.path != "/api/visitor/clearance-reset" &&
        req.path.rfind("/api/internal/", 0) != 0 &&
        req.path.rfind("/api/user/captcha/", 0) != 0) {
        const bool is_api = req.path.rfind("/api/", 0) == 0;
        const bool is_doc = !is_api && (req.method == "GET" || req.method == "HEAD") &&
                            (req.path == "/" || req.path == "/index.html" || req.path.find('.') == std::string::npos);
        if (is_api || is_doc) {
            const std::string cip = resolved_client_ip(req);
            const std::string cf_cc = trusted_cf_country(req);
            const auto risk = ip_classifier_.classify(cip, cf_cc);
            const bool resolved_attr = (risk.asn != 0 || risk.category != "residential");
            std::string fp_key;
            {
                std::shared_lock lk(store_.mutex());
                fp_key = effective_user_signing_key(store_.admin_);
            }
            const std::string prev_tok = req.cookie("sakura_ip_fp");
            bool had_valid_fp = false;
            bool attr_changed = false;
            std::string prev_cat;
            uint32_t prev_asn = 0;
            std::string prev_cc;
            if (!prev_tok.empty()) {
                std::string prev_raw;
                if (crypto::verify_token(fp_key, prev_tok, prev_raw)) {
                    const auto prev = json::parse(prev_raw, nullptr, false);
                    if (prev.is_object()) {
                        had_valid_fp = true;
                        prev_cat = string_field(prev, "cat");
                        const auto asn_it = prev.find("asn");
                        prev_asn = (asn_it != prev.end() && asn_it->is_number_unsigned())
                                       ? asn_it->get<uint32_t>()
                                       : 0;
                        prev_cc = string_field(prev, "cc");
                        // 1. 跨国家码变更（如 JP -> US）视为实质网络切换
                        if (!prev_cc.empty() && !risk.edge_country.empty() && prev_cc != risk.edge_country) {
                            attr_changed = true;
                        }
                        // 2. 已确认的原生住宅 IP 突变为机房/广播高危属性才触发升级重验；
                        //    同国机房多节点/双栈切换与 DNS 超时不重复踢出
                        if (resolved_attr && prev_asn != 0 && prev_cat == "residential" &&
                            risk.requires_human_verify()) {
                            attr_changed = true;
                        }
                    }
                }
            }
            // 本次 DNS 未解析出属性时保留上次已确认的类别与 ASN，防止 60s 缓存过期后误判突变
            const std::string next_cat = resolved_attr ? risk.category : (had_valid_fp && !prev_cat.empty() ? prev_cat : risk.category);
            const uint32_t next_asn = resolved_attr ? risk.asn : (had_valid_fp ? prev_asn : risk.asn);
            const std::string next_cc = !risk.edge_country.empty() ? risk.edge_country : prev_cc;
            const bool fp_updated = !had_valid_fp || attr_changed ||
                                    next_cat != prev_cat || next_asn != prev_asn || next_cc != prev_cc;
            if (fp_updated) {
                const json fp_now = {{"cat", next_cat}, {"asn", next_asn}, {"cc", next_cc}};
                const std::string signed_fp = crypto::sign_token(fp_key, fp_now.dump());
                resp.add_header("Set-Cookie", make_cookie("sakura_ip_fp", signed_fp, 86400, is_https_request(req)));
            }
            if (attr_changed) {
                const bool has_cf_clearance = !req.cookie("cf_clearance").empty();
                clear_cf_clearance_cookies(req, resp);
                resp.set_header("X-Sakura-Challenge-Required", "1");
                resp.set_header("Cache-Control", "private, no-store");
                if (is_api) {
                    ok_json(resp, {
                        {"error", "检测到网络 IP 属性变更，正在重新进行安全验证"},
                        {"challengeRequired", true},
                    }, 403);
                    return;
                }
                // 文档请求仅在原本携带 cf_clearance 时 302 触发边缘复验；未携带时直接放行，避免 302 自重定向死循环
                if (has_cf_clearance) {
                    const std::string safe_loc =
                        (!req.path.empty() && req.path.front() == '/' &&
                         !req.path.starts_with("//") && req.path.find('\\') == std::string::npos)
                        ? req.path : "/";
                    resp.status = 302;
                    resp.body.clear();
                    resp.set_header("Location", safe_loc);
                    return;
                }
            }
        }
    }

    // 按真实客户端 IP 桶（IPv6 归并 /64）进行分层滑动窗口限流（防批量注册、爆破与自动化刷接口）
    if (req.path.rfind("/api/", 0) == 0 && req.path != "/api/health") {
        const std::string cip = resolved_client_ip(req);
        const std::string cip_bucket = http::normalize_ip_bucket(cip);
        const bool external_ip = !http::is_loopback_ip_strict(cip);
        int retry_after = 0;
        bool allowed_rate = true;
        if (req.method == "POST" && req.path == "/api/user/register") {
            allowed_rate = rate_limiter_.allow("reg:" + cip_bucket, external_ip ? 8 : 120, 3600, retry_after);
        } else if (req.method == "POST" && req.path == "/api/user/email/start") {
            allowed_rate = rate_limiter_.allow("em:" + cip_bucket, external_ip ? 20 : 200, 600, retry_after);
        } else if (req.method == "POST" && req.path.rfind("/api/user/captcha/", 0) == 0) {
            allowed_rate = rate_limiter_.allow("cap:" + cip_bucket, 40, 60, retry_after);
        } else if (is_write) {
            allowed_rate = rate_limiter_.allow("wr:" + cip_bucket, external_ip ? 120 : 600, 60, retry_after);
        } else {
            allowed_rate = rate_limiter_.allow("rd:" + cip_bucket, external_ip ? 300 : 1200, 60, retry_after);
        }
        if (!allowed_rate) {
            resp.set_header("Retry-After", std::to_string(retry_after));
            err_json(resp, 429, "请求过于频繁，请稍后再试");
            return;
        }
    }

    bool hide_search = true;
    bool site_locked = false;
    {
        std::shared_lock lk(store_.mutex());
        hide_search = store_.settings_.hide_from_search;
        site_locked = store_.is_site_locked_locked();
    }
    if (hide_search) resp.set_header("X-Robots-Tag", "noindex, nofollow");
    if (hide_search && core::to_lower_ascii(req.path) == "/robots.txt" && (req.method == "GET" || req.method == "HEAD")) {
        resp.text(200, "User-agent: *\nDisallow: /\n", "text/plain; charset=utf-8");
        resp.set_header("Cache-Control", "no-store");
        return;
    }

    Identity id = resolve_identity(req);
    const bool worker_ok = autotag_worker_authorized(store_, req);
    if (site_locked && !id.is_admin && !id.site_unlocked && !worker_ok) {
        const bool is_static_shell = (req.method == "GET" || req.method == "HEAD") &&
            (req.path == "/" || req.path == "/index.html" || req.path == "/favicon.ico" ||
             req.path == "/img/favicon.svg" || req.path.rfind("/css/", 0) == 0 ||
             req.path.rfind("/i18n/", 0) == 0 || req.path.rfind("/js/", 0) == 0);
        const bool is_allowed_api =
            (req.method == "GET" && (req.path == "/api/health" || req.path == "/api/visitor/settings" || req.path == "/api/admin/session")) ||
            (req.method == "POST" && (req.path == "/api/visitor/site-unlock" || req.path == "/api/visitor/clearance-reset" || req.path == "/api/admin/login"));
        if (req.path == "/api/health" && req.method == "GET") {
            ok_json(resp, {{"ok", true}, {"locked", true}});
            return;
        }
        if (req.path == "/api/visitor/settings" && req.method == "GET") {
            const auto s = store_.settings_copy();
            ok_json(resp, {
                {"siteName", s.site_name},
                {"siteNameEn", s.site_name_en},
                {"tagline", s.tagline},
                {"version", s.version},
                {"siteLocked", true},
                {"siteAccessMode", s.site_access_mode},
                {"siteAccessHint", s.site_access_hint},
                {"siteAccessConfigured", true},
                {"hideFromSearch", s.hide_from_search},
                {"backgroundUrl", nullptr},
            });
            return;
        }
        if (!is_static_shell && !is_allowed_api) {
            if (req.path.rfind("/api/", 0) == 0) {
                ok_json(resp, {{"error", "站点已加密，请输入访问口令"}, {"siteLocked", true}}, 401);
            } else {
                resp.text(404, "Not Found");
                resp.set_header("Cache-Control", "no-store");
            }
            return;
        }
    }
    if (handle_media(req, resp, id)) return;

    const bool is_user_unlock_throttle = req.method == "POST" && req.path == "/api/user/unlock" && !id.user_id.empty();
    const bool is_user_pw_throttle = req.method == "POST" && req.path == "/api/user/password" && !id.user_id.empty();
    if (is_user_unlock_throttle || is_user_pw_throttle ||
        (req.method == "POST" && (req.path == "/api/admin/login" || req.path == "/api/user/login" ||
                                  req.path == "/api/visitor/site-unlock" || req.path == "/api/visitor/folder-unlock"))) {
        auto now = unix_now();
        const std::string cip_bucket = http::normalize_ip_bucket(resolved_client_ip(req));
        std::vector<std::string> keys;
        keys.push_back(req.path + ":" + cip_bucket);
        if (is_user_unlock_throttle || is_user_pw_throttle) {
            keys.push_back(req.path + ":u:" + id.user_id);
        }
        const bool is_folder_unlock = req.path == "/api/visitor/folder-unlock";
        if (is_folder_unlock) {
            const auto preview_body = json::parse(req.body, nullptr, false);
            if (preview_body.is_object()) {
                std::string f = util::trim(string_field(preview_body, "folder"));
                std::replace(f.begin(), f.end(), '\\', '/');
                while (!f.empty() && f.front() == '/') f.erase(f.begin());
                while (!f.empty() && f.back() == '/') f.pop_back();
                if (!f.empty()) keys[0] += ":" + core::to_lower_ascii(f);
            }
        }
        {
            std::lock_guard guard(auth_mutex_);
            int64_t retry_after = 0;
            for (const auto& k : keys) {
                auto it = attempts_.find(k);
                if (it != attempts_.end() && it->second.locked_until > now) {
                    retry_after = std::max(retry_after, it->second.locked_until - now);
                }
            }
            if (retry_after > 0) {
                resp.set_header("Retry-After", std::to_string(retry_after));
                err_json(resp, 429, "尝试次数过多，请稍后再试");
                return;
            }
        }
        if (req.path == "/api/admin/login") handle_admin(req, resp, id);
        else if (req.path == "/api/user/login" || is_user_unlock_throttle || is_user_pw_throttle) handle_user(req, resp, id);
        else handle_visitor(req, resp, id);
        const bool is_unlock_route = is_folder_unlock || req.path == "/api/visitor/site-unlock";
        const bool count_failure = is_user_unlock_throttle ? (resp.status == 400)
                                 : is_user_pw_throttle     ? (resp.status == 401)
                                 : is_unlock_route         ? (resp.status == 401 || resp.status == 404)
                                                           : (resp.status != 200);
        const size_t max_failures = is_user_unlock_throttle ? 12 : 8;
        const int64_t lock_secs = is_user_unlock_throttle ? 300 : 180;
        std::lock_guard guard(auth_mutex_);
        if (resp.status == 200) {
            for (const auto& k : keys) attempts_.erase(k);
        } else if (count_failure) {
            for (const auto& k : keys) {
                if (attempts_.size() >= 16384) {
                    std::erase_if(attempts_, [&](const auto& kv) {
                        return kv.second.locked_until <= now &&
                               (kv.second.failures.empty() || kv.second.failures.back() <= now - 600);
                    });
                    if (attempts_.size() >= 16384) {
                        std::vector<std::pair<int64_t, decltype(attempts_)::iterator>> activity;
                        activity.reserve(attempts_.size());
                        for (auto it = attempts_.begin(); it != attempts_.end(); ++it) {
                            const auto& [failures, locked_until] = it->second;
                            activity.emplace_back(std::max(locked_until, failures.empty() ? int64_t(0) : failures.back()), it);
                        }
                        const auto oldest_end = activity.begin() + activity.size() / 4;
                        std::nth_element(activity.begin(), oldest_end, activity.end(), [](const auto& a, const auto& b) {
                            return a.first < b.first;
                        });
                        for (auto it = activity.begin(); it != oldest_end; ++it) attempts_.erase(it->second);
                    }
                }
                auto& entry = attempts_[k];
                auto& failures = entry.failures;
                while (!failures.empty() && failures.front() <= now - 600) failures.pop_front();
                failures.push_back(now);
                if (failures.size() >= max_failures) {
                    entry.locked_until = now + lock_secs;
                    failures.clear();
                }
            }
        }
        return;
    }
    if (req.method == "POST" && (req.path == "/api/user/logout" || req.path == "/api/admin/logout")) {
        const bool admin = req.path == "/api/admin/logout";
        // 与主分支一致：登出豁免 CSRF，避免 CSRF 过期时无法退出，但仍撤销已验证有效的会话令牌。
        std::vector<std::pair<std::string, int64_t>> to_revoke;
        const int64_t check_now = unix_now();
        if (admin) {
            if (id.is_admin) {
                if (auto tok = req.cookie("sakura_session"); !tok.empty()) {
                    const int64_t exp = id.admin_exp > check_now ? std::min<int64_t>(id.admin_exp, check_now + 7 * 86400)
                                                                 : check_now + 7 * 86400;
                    to_revoke.emplace_back(std::move(tok), exp);
                }
            }
        } else {
            const std::string cookie_tok = sakura::util::trim(req.cookie("sakura_user"));
            const std::string bearer_tok = extract_bearer_token(req);
            if (!cookie_tok.empty() || !bearer_tok.empty()) {
                std::string user_key;
                {
                    std::shared_lock lk(store_.mutex());
                    user_key = effective_user_signing_key(store_.admin_);
                }
                const auto accept_valid_user_tok = [&](const std::string& cand) {
                    if (cand.empty()) return;
                    std::string payload;
                    if (!crypto::verify_token(user_key, cand, payload)) return;
                    const auto j = json::parse(payload, nullptr, false);
                    if (!j.is_object()) return;
                    const auto exp_it = j.find("exp");
                    const int64_t exp = (exp_it != j.end() && exp_it->is_number_integer()) ? exp_it->get<int64_t>() : 0;
                    if (string_field(j, "role") == "user" && exp > check_now) {
                        to_revoke.emplace_back(cand, std::min<int64_t>(exp, check_now + 30 * 86400));
                    }
                };
                accept_valid_user_tok(cookie_tok);
                if (bearer_tok != cookie_tok) accept_valid_user_tok(bearer_tok);
            }
        }
        if (!to_revoke.empty()) {
            std::lock_guard guard(auth_mutex_);
            auto& bucket = admin ? admin_revoked_ : user_revoked_;
            auto now = unix_now();
            std::erase_if(bucket, [&](const auto& item) { return item.second <= now; });
            static constexpr size_t kMaxRevokedEntries = 16384;
            if (bucket.size() >= kMaxRevokedEntries) {
                std::vector<std::pair<int64_t, std::string>> order;
                order.reserve(bucket.size());
                for (const auto& [tok, exp] : bucket) order.emplace_back(exp, tok);
                const size_t evict = order.size() / 4;
                std::nth_element(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(evict), order.end());
                for (size_t i = 0; i < evict; ++i) bucket.erase(order[i].second);
            }
            for (const auto& [tok, exp] : to_revoke) bucket[tok] = exp;
        }
    }

    if (req.path == "/api/health" && req.method == "GET") {
        bool unrestricted = false;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const bool bypass = id.is_admin;
        size_t image_count = 0;
        if (bypass) {
            image_count = store_.images_.size();
        } else {
            for (const auto& im : store_.images_) {
                if (!im.visible) continue;
                if (!store_.image_allowed_by_folder_locks_locked(im, false, id.unlocked_folders)) continue;
                if (!core::image_allowed_by_rating(im, unrestricted, allowed)) continue;
                ++image_count;
            }
        }
        int tag_count = static_cast<int>(store_.list_tags_locked(
            bypass, unrestricted, allowed, "", false, 0, bypass, id.unlocked_folders).size());
        ok_json(resp, {
            {"ok", true},
            {"images", image_count},
            {"tags", tag_count},
            {"revision", store_.revision_},
            {"lastIndexUtc", store_.last_index_utc_},
            {"sourceFiles", image_count},
        });
        return;
    }

    if (req.path.rfind("/api/visitor/", 0) == 0 && handle_visitor(req, resp, id)) return;
    if (req.path.rfind("/api/user/", 0) == 0 && handle_user(req, resp, id)) return;
    if (req.path.rfind("/api/admin/", 0) == 0 && handle_admin(req, resp, id)) return;

    if (req.path.rfind("/api/", 0) == 0) {
        err_json(resp, 404, "Not found");
        return;
    }
    handle_static(req, resp, id);
}

static json build_admin_folders_locked(const core::Store& store) {
    std::map<std::string, std::pair<int, bool>> fstats;
    for (const auto& im : store.images_) {
        if (im.folder.empty()) continue;
        auto& [count, visible] = fstats[im.folder];
        ++count;
        visible = visible || im.visible;
    }
    for (const auto& lock : store.folder_locks_) {
        fstats.try_emplace(lock.folder, 0, false);
    }
    json folders = json::array();
    for (const auto& [name, stats] : fstats) {
        const auto* lock = store.find_folder_lock_locked(name);
        json entry = {{"name", name}, {"count", stats.first}, {"visible", stats.second},
                      {"isSeries", store.is_series_folder_locked(name)},
                      {"isLocked", lock != nullptr}};
        if (lock && !lock->hint.empty()) entry["lockHint"] = lock->hint;
        folders.push_back(std::move(entry));
    }
    return folders;
}

bool Router::handle_admin(const http::Request& req, http::Response& resp, Identity& id) {
    if (handle_admin_auth_and_worker(req, resp, id)) return true;

    // 其余所有 /api/admin/* 接口均需管理员鉴权 + 写操作 CSRF 校验
    if (!require_admin(req, resp, id, true)) return true;
    if (autotag_admin_routes(store_, req, resp)) return true;
    if (admin_routes(store_, req, resp)) return true;
    if (review_routes(store_, req, resp, {}, true)) return true;

    return handle_admin_library_meta(req, resp, id) ||
           handle_admin_site_and_users(req, resp, id);
}

bool Router::handle_admin_auth_and_worker(const http::Request& req, http::Response& resp, Identity& id) {
    if (req.path == "/api/admin/session" && req.method == "GET") {
        if (!id.is_admin) {
            if (!req.cookie("sakura_session").empty())
                resp.add_header("Set-Cookie", make_cookie("sakura_session", "", 0, is_https_request(req)));
            ok_json(resp, {{"authenticated", false}}, 401);
            return true;
        }
        auto a = store_.admin_copy();
        ok_json(resp, {
            {"authenticated", true},
            {"username", a.username},
            {"csrf", id.admin_csrf},
            {"expiresUtc", unix_to_utc_iso(id.admin_exp)},
        });
        return true;
    }

    if (req.path == "/api/admin/login" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string uname = body.value("username", "");
        std::string pass = body.value("password", "");
        auto a = store_.admin_copy();
        if ((!uname.empty() && uname != a.username) || !crypto::verify_password(pass, a.password_hash, a.salt, a.iterations)) {
            err_json(resp, 401, "用户名或口令不正确");
            return true;
        }
        std::string csrf = crypto::random_base64url(24);
        const auto exp = unix_now() + 7 * 86400;
        json payload = {{"role", "admin"}, {"csrf", csrf}, {"exp", exp}};
        resp.add_header("Set-Cookie", make_cookie("sakura_session",
                                                  crypto::sign_token(a.session_key, payload.dump()),
                                                  7 * 86400, is_https_request(req)));
        ok_json(resp, {
            {"ok", true}, {"authenticated", true}, {"username", a.username},
            {"csrf", csrf}, {"expiresUtc", unix_to_utc_iso(exp)},
            {"useInitialPassword", !a.initial_password.empty() && a.password_changed_utc.empty()},
        });
        return true;
    }

    if (req.path == "/api/admin/logout" && req.method == "POST") {
        resp.add_header("Set-Cookie", make_cookie("sakura_session", "", 0, is_https_request(req)));
        ok_json(resp, {{"ok", true}});
        return true;
    }

    // Worker 优先走回环鉴权，允许本机进程凭令牌调用。
    if (req.path.starts_with("/api/admin/autotag/worker/")) {
        if (!is_direct_loopback(req)) {
            err_json(resp, 403, "仅允许本机回环访问");
            return true;
        }
        if (req.method == "GET" && req.path == "/api/admin/autotag/worker/token") {
            if (!require_admin(req, resp, id, false)) return true;
            static std::mutex token_mutex;
            std::lock_guard lock(token_mutex);
            const auto path = store_.paths().data_dir / path_from_utf8(".autotag-token");
            std::string token;
            if (std::ifstream input(path, std::ios::binary); input >> token) {
                ok_json(resp, {{"ok", true}, {"token", token}});
                return true;
            }

            if (store_.scan_running_) {
                err_json(resp, 409, "图库正在重新索引，请稍后重试");
                return true;
            }
            token = crypto::random_hex(32);
            try {
                core::write_file_atomic(path, token + "\n", true);
            } catch (const std::exception&) {
                err_json(resp, 500, "无法保存 Worker 令牌");
                return true;
            }
            ok_json(resp, {{"ok", true}, {"token", token}});
            return true;
        }
        const auto csrf = req.header("x-csrf-token");
        const bool is_admin_csrf_ok = id.is_admin && !csrf.empty() &&
            crypto::constant_time_eq(csrf, id.admin_csrf);
        if (autotag_worker_routes(store_, req, resp, is_admin_csrf_ok)) return true;
    }

    return false;
}

bool Router::handle_admin_library_meta(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.path == "/api/admin/overview" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        int hidden = 0;
        int64_t total_bytes = 0;
        std::unordered_set<std::string> tag_set;
        for (const auto& im : store_.images_) {
            if (!im.visible) ++hidden;
            total_bytes += im.size;
            for (const auto& t : im.tags) tag_set.insert(core::to_lower_ascii(t));
        }
        for (const auto& t : store_.extra_tags_) tag_set.insert(core::to_lower_ascii(t));
        json bgs = json::array();
        for (const auto& b : store_.backgrounds_) {
            bgs.push_back({{"id", b.id}, {"fileName", b.file_name}, {"label", b.label},
                           {"addedUtc", b.added_utc}, {"url", "/bg/" + b.id + "/960.jpg"}});
        }
        int p_up = 0, p_sg = 0, p_dl = 0, p_pm = 0;
        for (const auto& x : store_.uploads_) if (x.status == "pending") ++p_up;
        for (const auto& x : store_.suggestions_) if (x.status == "pending") ++p_sg;
        for (const auto& x : store_.deletions_) if (x.status == "pending") ++p_dl;
        for (const auto& x : store_.permissions_) if (x.status == "pending") ++p_pm;
        const bool scanning = store_.scan_running_.load();

        ok_json(resp, {
            {"images", store_.images_.size()},
            {"hidden", hidden},
            {"tags", tag_set.size()},
            {"folders", build_admin_folders_locked(store_)},
            {"totalBytes", total_bytes},
            {"revision", store_.revision_},
            {"logWriteFailures", sakura::util::log_write_failures()},
            {"pendingUploads", p_up},
            {"pendingSuggestions", p_sg},
            {"pendingDeletions", p_dl},
            {"pendingPermissions", p_pm},
            {"lastIndexUtc", store_.last_index_utc_},
            {"scan", {
                {"running", scanning},
                {"phase", scanning ? "scanning" : "idle"},
                {"current", scanning ? store_.scan_current_.load() : store_.last_scan_.total},
                {"total", scanning ? store_.scan_total_.load() : store_.last_scan_.total},
                {"detail", nullptr},
                {"last", req.query_param("summary") == "true" ? json(nullptr) : store_.scan_result_locked()},
                {"finishedUtc", store_.last_scan_.finished_utc},
            }},
            {"backgrounds", bgs},
            {"useInitialPassword", !store_.admin_.initial_password.empty() && store_.admin_.password_changed_utc.empty()},
            {"sourceRoot", utf8_path(store_.paths().source_root)},
        });
        return true;
    }

    if (req.path == "/api/admin/tags") {
        if (req.method == "GET") {
            ok_json(resp, store_.list_tags(true, true, {}, "", true, 0, true));
            return true;
        }
        if (req.method == "POST") {
            auto body = parse_json_body(req);
            const auto name = core::normalize_tag(body.value("name", ""));
            if (name.empty()) { err_json(resp, 400, "标签名不能为空"); return true; }
            const auto low = core::to_lower_ascii(name);
            bool created = false;
            {
                std::unique_lock lk(store_.mutex());
                if (store_.scan_running_) { err_json(resp, 409, "图库正在重新索引，请稍后重试"); return true; }
                bool exists = false;
                for (const auto& im : store_.images_) {
                    for (const auto& t : im.tags) {
                        if (core::to_lower_ascii(t) == low) { exists = true; break; }
                    }
                    if (exists) break;
                }
                if (!exists) {
                    for (const auto& t : store_.extra_tags_) {
                        if (core::to_lower_ascii(t) == low) { exists = true; break; }
                    }
                }
                if (!exists) {
                    store_.extra_tags_.push_back(name);
                    ++store_.revision_;
                    store_.save_library_locked();
                    created = true;
                }
            }
            ok_json(resp, {{"ok", true}, {"created", created}, {"name", name}});
            return true;
        }
    }

    if (req.path.starts_with("/api/admin/tags/") && req.method == "DELETE") {
        const auto name = core::normalize_tag(req.path.substr(sizeof("/api/admin/tags/") - 1));
        int removed = 0;
        if (!name.empty()) {
            const auto low = core::to_lower_ascii(name);
            std::unique_lock lk(store_.mutex());
            if (store_.scan_running_) { err_json(resp, 409, "图库正在重新索引，请稍后重试"); return true; }
            for (auto& im : store_.images_) {
                const auto before = im.tags.size();
                std::erase_if(im.tags, [&](const std::string& t) { return core::to_lower_ascii(t) == low; });
                removed += static_cast<int>(before - im.tags.size());
            }
            const auto before_extra = store_.extra_tags_.size();
            std::erase_if(store_.extra_tags_, [&](const std::string& t) { return core::to_lower_ascii(t) == low; });
            removed += static_cast<int>(before_extra - store_.extra_tags_.size());
            if (removed > 0) {
                ++store_.revision_;
                store_.save_library_locked();
            }
        }
        ok_json(resp, {{"ok", true}, {"removed", removed}});
        return true;
    }

    if (req.path == "/api/admin/folders" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        ok_json(resp, build_admin_folders_locked(store_));
        return true;
    }

    if (req.path == "/api/admin/folders/visibility" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string folder = body.value("targetFolder", "");
        bool vis = false;
        if (body.contains("extraTags") && body["extraTags"].is_array()) {
            for (const auto& x : body["extraTags"]) if (x.is_string() && x.get<std::string>() == "visible") vis = true;
        }
        std::unique_lock lk(store_.mutex());
        if (store_.scan_running_) { err_json(resp, 409, "图库正在重新索引，请稍后重试"); return true; }
        int changed = 0;
        for (auto& im : store_.images_) {
            if (im.visible != vis && (im.folder == folder || im.folder.starts_with(folder + "/"))) {
                im.visible = vis;
                ++changed;
            }
        }
        if (changed) { ++store_.revision_; store_.save_library_locked(); }
        ok_json(resp, {{"ok", true}, {"changed", changed}, {"folder", folder}, {"visible", vis}});
        return true;
    }

    if (req.path == "/api/admin/images/tags" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::unordered_set<std::string> ids;
        if (body.contains("ids") && body["ids"].is_array()) {
            for (const auto& x : body["ids"]) if (x.is_string()) ids.insert(x.get<std::string>());
        }
        std::vector<std::string> add, rem;
        if (body.contains("add") && body["add"].is_array()) {
            for (const auto& x : body["add"]) if (x.is_string()) add.push_back(x.get<std::string>());
        }
        if (body.contains("remove") && body["remove"].is_array()) {
            for (const auto& x : body["remove"]) if (x.is_string()) rem.push_back(x.get<std::string>());
        }
        const auto empty_tag = [](const std::string& tag) { return core::normalize_tag(tag).empty(); };
        std::erase_if(add, empty_tag);
        std::erase_if(rem, empty_tag);
        std::optional<bool> visible_opt;
        if (body.contains("visible") && body["visible"].is_boolean()) visible_opt = body["visible"].get<bool>();
        const auto filter = body.find("filter");
        const bool use_filter = ids.empty() && filter != body.end() && filter->is_object();
        if ((ids.empty() && !use_filter) || (add.empty() && rem.empty() && !visible_opt.has_value())) {
            err_json(resp, 400, "请选择图片和需要更改的内容");
            return true;
        }
        std::unique_lock lk(store_.mutex());
        if (use_filter) {
            // 在同一把锁下筛选和写入，避免图库在两步之间发生变化。
            const auto matched = store_.matching_image_ids_locked(parse_admin_filter(*filter));
            if (matched.empty()) {
                ok_json(resp, {{"ok", true}, {"updated", 0}, {"changed", 0}, {"requested", 0}, {"batchId", ""}});
                return true;
            }
            ids.insert(matched.begin(), matched.end());
        }
        if (store_.tag_batches_corrupt()) {
            err_json(resp, 500, "标签批次记录已损坏");
            return true;
        }
        if (store_.scan_running_) {
            err_json(resp, 409, "图库正在重新索引，请稍后重试");
            return true;
        }
        const core::ImageTagEdit edit{std::move(add), std::move(rem), visible_opt};
        core::TagBatchRecord batch;
        batch.source = "manual";
        core::TagWrite write;
        for (const auto& iid : ids) {
            auto* im = store_.find_image_locked(iid);
            if (!im) continue;
            auto update = store_.build_tag_update_locked(*im, edit, true);
            if (!update.changed()) continue;
            batch.items.push_back(std::move(update.delta));
            write.images.push_back(std::move(update));
        }
        const auto updated = write.images.size();
        std::string batch_id;
        if (updated) {
            batch.batch_id = batch_id = crypto::random_hex(16);
            batch.created_utc = core::now_utc_iso();
            write.batches = store_.tag_batches_;
            write.batches->push_back(std::move(batch));
            store_.commit_tag_write_locked(std::move(write));
        }
        ok_json(resp, {{"ok", true}, {"updated", updated}, {"changed", updated},
                       {"requested", ids.size()}, {"batchId", batch_id}});
        return true;
    }

    if (req.path == "/api/admin/index-options") {
        if (req.method == "GET") {
            std::shared_lock lk(store_.mutex());
            ok_json(resp, {{"exclude", store_.exclude_folders_}, {"maxDepth", store_.max_depth_},
                           {"noTagFolders", store_.no_tag_folders_}, {"seriesFolders", store_.series_folders_}});
            return true;
        } else if (req.method == "POST") {
            auto body = parse_json_body(req);
            std::unique_lock lk(store_.mutex());
            if (store_.scan_running_) { err_json(resp, 409, "图库正在重新索引，请稍后重试"); return true; }
            if (body.contains("exclude") && body["exclude"].is_array()) {
                store_.exclude_folders_.clear();
                for (const auto& x : body["exclude"]) if (x.is_string()) store_.exclude_folders_.push_back(x.get<std::string>());
            }
            const auto update_folders = [&](const char* key, std::vector<std::string>& folders, bool as_tag) {
                const auto entries = body.find(key);
                if (entries == body.end() || !entries->is_array()) return;
                std::unordered_set<std::string> seen;
                folders.clear();
                for (const auto& x : *entries) {
                    if (!x.is_string()) continue;
                    auto folder = x.get<std::string>();
                    if (as_tag) {
                        folder = core::normalize_tag(folder);
                    } else {
                        std::replace(folder.begin(), folder.end(), '\\', '/');
                        folder = sakura::util::trim(folder);
                    }
                    if (!folder.empty() && seen.insert(core::to_lower_ascii(folder)).second)
                        folders.push_back(std::move(folder));
                }
            };
            update_folders("noTagFolders", store_.no_tag_folders_, true);
            update_folders("seriesFolders", store_.series_folders_, false);
            if (body.contains("maxDepth") && body["maxDepth"].is_number_integer())
                store_.max_depth_ = std::clamp(body["maxDepth"].get<int>(), 1, 12);
            store_.save_index_options_locked();
            ok_json(resp, {{"ok", true}, {"exclude", store_.exclude_folders_}, {"maxDepth", store_.max_depth_},
                           {"noTagFolders", store_.no_tag_folders_}, {"seriesFolders", store_.series_folders_}});
            return true;
        }
    }

    if (req.path == "/api/admin/reindex" && req.method == "POST") {
        const bool force_full = req.query_param("forceFull") == "true";
        auto folder = req.query_param("folder");
        if (!req.query.contains("folder") && !req.body.empty()) {
            const auto body = parse_json_body(req);
            if (auto it = body.find("folder"); it != body.end() && it->is_string()) folder = it->get<std::string>();
        }
        bool started;
        try {
            started = store_.start_reindex_async(force_full, folder);
        } catch (const std::exception& ex) {
            err_json(resp, 400, ex.what());
            return true;
        }
        ok_json(resp, {
            {"ok", true},
            {"running", true},
            {"message", started ? "已开始重新索引" : "已有索引任务在运行"},
        });
        return true;
    }

    if (req.path == "/api/admin/reindex/status" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        const bool scanning = store_.scan_running_.load();
        ok_json(resp, {
            {"running", scanning},
            {"phase", scanning ? "scanning" : "idle"},
            {"current", scanning ? store_.scan_current_.load() : store_.last_scan_.total},
            {"total", scanning ? store_.scan_total_.load() : store_.last_scan_.total},
            {"detail", nullptr},
            {"finishedUtc", store_.last_scan_.finished_utc},
            {"last", {
                {"total", store_.last_scan_.total}, {"added", store_.last_scan_.added},
                {"removed", store_.last_scan_.removed}, {"duplicates", store_.last_scan_.duplicates},
                {"skippedFolders", store_.last_scan_.skipped_folders}, {"seconds", store_.last_scan_.seconds},
            }},
            {"log", store_.scan_log_},
        });
        return true;
    }

    if (req.path == "/api/admin/moves" && req.method == "GET") {
        const int take = std::clamp(sakura::util::parse_int(req.query_param("take"), 50), 1, 500);
        fs::path p = store_.paths().data_dir / "move-log.json";
        json arr = json::array();
        {
            std::shared_lock lk(store_.mutex());
            std::ifstream ifs(p);
            if (ifs) {
                arr = json::parse(ifs, nullptr, false);
                if (arr.is_discarded() || !arr.is_array()) {
                    std::cerr << "[sakura] failed to parse move-log.json\n";
                    arr = json::array();
                }
            }
        }
        json entries = json::array();
        for (auto it = arr.rbegin(); it != arr.rend() && static_cast<int>(entries.size()) < take; ++it) {
            entries.push_back(*it);
        }
        ok_json(resp, {{"file", utf8_path(p)}, {"total", arr.size()}, {"entries", std::move(entries)}});
        return true;
    }

    return false;
}

bool Router::handle_admin_site_and_users(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.path == "/api/admin/settings" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string new_access_pw;
        bool update_access_pw = false;
        if (body.contains("siteAccessPassword") && body["siteAccessPassword"].is_string()) {
            new_access_pw = body["siteAccessPassword"].get<std::string>();
            if (!new_access_pw.empty()) {
                if (sakura::util::utf8_codepoints(new_access_pw) < 4 || new_access_pw.size() > 128) {
                    err_json(resp, 400, "整站访问口令长度需在 4 到 128 个字符之间");
                    return true;
                }
                update_access_pw = true;
            }
        }
        // 在锁外执行 PBKDF2，避免阻塞其他读请求。
        std::string new_access_hash, new_access_salt;
        if (update_access_pw) {
            auto [h, s] = crypto::hash_password(new_access_pw);
            new_access_hash = std::move(h);
            new_access_salt = std::move(s);
        }
        std::unique_lock lk(store_.mutex());
        auto next = store_.settings_;
        if (body.contains("siteName") && body["siteName"].is_string()) {
            auto v = normalize_bio(body["siteName"].get<std::string>());
            if (!v.empty()) next.site_name = std::move(v);
        }
        if (body.contains("siteNameEn") && body["siteNameEn"].is_string())
            next.site_name_en = normalize_bio(body["siteNameEn"].get<std::string>());
        if (body.contains("tagline") && body["tagline"].is_string())
            next.tagline = normalize_newlines_trim(body["tagline"].get<std::string>());
        if (body.contains("version") && body["version"].is_string()) {
            auto v = normalize_bio(body["version"].get<std::string>());
            if (sakura::util::utf8_codepoints(v) > 24) { err_json(resp, 400, "版本号最多 24 个字"); return true; }
            if (!v.empty()) next.version = std::move(v);
        }
        if (body.contains("announcement") && body["announcement"].is_string()) {
            auto v = normalize_newlines_trim(body["announcement"].get<std::string>());
            if (sakura::util::utf8_codepoints(v) > 4000) { err_json(resp, 400, "公告最多 4000 个字"); return true; }
            next.announcement = std::move(v);
        }
        if (body.contains("contact") && body["contact"].is_string()) {
            auto v = normalize_newlines_trim(body["contact"].get<std::string>());
            if (sakura::util::utf8_codepoints(v) > 2000) { err_json(resp, 400, "联系方式最多 2000 个字"); return true; }
            next.contact = std::move(v);
        }
        if (body.contains("guide") && body["guide"].is_string()) {
            auto v = normalize_newlines_trim(body["guide"].get<std::string>());
            const size_t n = sakura::util::utf8_codepoints(v);
            if (n > 0 && n < 10) { err_json(resp, 400, "使用说明至少 10 个字"); return true; }
            if (n > 8000) { err_json(resp, 400, "使用说明最多 8000 个字"); return true; }
            next.guide = std::move(v);
        }
        if (body.contains("tagRules") && body["tagRules"].is_string()) {
            auto v = normalize_newlines_trim(body["tagRules"].get<std::string>());
            const size_t n = sakura::util::utf8_codepoints(v);
            if (n > 0 && n < 10) { err_json(resp, 400, "标签规范至少 10 个字"); return true; }
            if (n > 2000) { err_json(resp, 400, "标签规范最多 2000 个字"); return true; }
            next.tag_rules = std::move(v);
        }
        if (body.contains("uploadRules") && body["uploadRules"].is_string()) {
            auto v = normalize_newlines_trim(body["uploadRules"].get<std::string>());
            const size_t n = sakura::util::utf8_codepoints(v);
            if (n > 0 && n < 10) { err_json(resp, 400, "上传规范至少 10 个字"); return true; }
            if (n > 2000) { err_json(resp, 400, "上传规范最多 2000 个字"); return true; }
            next.upload_rules = std::move(v);
        }
        if (body.contains("clearBackground") && body["clearBackground"].is_string() &&
            body["clearBackground"].get<std::string>() == "true") {
            next.background_id.clear();
        } else if (body.contains("backgroundId")) {
            std::string bid = body["backgroundId"].is_string() ? body["backgroundId"].get<std::string>() : "";
            if (!bid.empty() && std::none_of(store_.backgrounds_.begin(), store_.backgrounds_.end(),
                                             [&](const auto& b) { return b.id == bid; })) {
                err_json(resp, 400, "指定的背景图不存在");
                return true;
            }
            next.background_id = std::move(bid);
        }
        if (body.contains("backgroundBlur") && body["backgroundBlur"].is_number_integer())
            next.background_blur = std::clamp(body["backgroundBlur"].get<int>(), 0, 40);
        if (body.contains("backgroundDim") && body["backgroundDim"].is_number_integer())
            next.background_dim = std::clamp(body["backgroundDim"].get<int>(), 0, 90);
        if (body.contains("pageSize") && body["pageSize"].is_number_integer())
            next.page_size = std::clamp(body["pageSize"].get<int>(), 12, 200);
        if (body.contains("heroEnabled") && body["heroEnabled"].is_boolean()) next.hero_enabled = body["heroEnabled"];
        if (body.contains("showFilenames") && body["showFilenames"].is_boolean()) next.show_filenames = body["showFilenames"];
        if (body.contains("allowVideo") && body["allowVideo"].is_boolean()) next.allow_video = body["allowVideo"];
        if (body.contains("hideFromSearch") && body["hideFromSearch"].is_boolean()) next.hide_from_search = body["hideFromSearch"];
        if (body.contains("encryptRestrictedMedia") && body["encryptRestrictedMedia"].is_boolean())
            next.encrypt_restricted_media = body["encryptRestrictedMedia"];
        if (body.contains("stripRestrictedMetadata") && body["stripRestrictedMetadata"].is_boolean())
            next.strip_restricted_metadata = body["stripRestrictedMetadata"];
        if (body.contains("siteAccessHint") && body["siteAccessHint"].is_string()) {
            auto hint = normalize_bio(body["siteAccessHint"].get<std::string>());
            if (sakura::util::utf8_codepoints(hint) > 120) { err_json(resp, 400, "口令提示最多 120 个字"); return true; }
            next.site_access_hint = std::move(hint);
        }
        if (update_access_pw) {
            next.site_access_password_hash = std::move(new_access_hash);
            next.site_access_salt = std::move(new_access_salt);
            next.site_access_iterations = crypto::kDefaultPbkdf2Iterations;
            next.site_access_version = crypto::random_hex(8);
        }
        if (body.contains("siteAccessMode") && body["siteAccessMode"].is_string()) {
            const std::string mode = body["siteAccessMode"].get<std::string>();
            if (mode != "off" && mode != "password") { err_json(resp, 400, "整站访问模式不合法"); return true; }
            if (mode == "password" && next.site_access_password_hash.empty()) {
                err_json(resp, 400, "首次开启整站口令时请先设置访问口令（至少 4 位）");
                return true;
            }
            if (mode != next.site_access_mode) {
                next.site_access_mode = mode;
                next.site_access_version = crypto::random_hex(8);
            }
        }
        store_.settings_ = std::move(next);
        store_.save_settings_locked();
        ok_json(resp, {{"ok", true}, {"settings", store_.settings_json_locked()}});
        return true;
    }

    if (req.path == "/api/admin/password" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string cur = body.value("currentPassword", "");
        std::string nw = body.value("newPassword", "");
        std::string cf = body.value("confirmPassword", "");
        auto a = store_.admin_copy();
        if (!crypto::verify_password(cur, a.password_hash, a.salt, a.iterations)) {
            err_json(resp, 401, "当前口令不正确");
            return true;
        }
        if (nw.size() < 8 || nw != cf) { err_json(resp, 400, "新口令至少 8 位且两次需一致"); return true; }
        auto [h, s] = crypto::hash_password(nw);
        std::unique_lock lk(store_.mutex());
        if (store_.admin_.password_hash != a.password_hash) {
            err_json(resp, 409, "口令已变更，请重试");
            return true;
        }
        store_.admin_.password_hash = h;
        store_.admin_.salt = s;
        store_.admin_.iterations = crypto::kDefaultPbkdf2Iterations;
        store_.admin_.initial_password.clear();
        store_.admin_.password_changed_utc = core::now_utc_iso();
        // 改密仅轮换管理员签名密钥；先固化旧的用户签名密钥，避免连坐踢掉全站普通用户。
        if (store_.admin_.user_session_key.empty()) {
            store_.admin_.user_session_key = user_signing_key(store_.admin_.session_key);
        }
        store_.admin_.session_key = crypto::random_hex(32);
        store_.save_admin_locked();
        resp.add_header("Set-Cookie", make_cookie("sakura_session", "", 0, is_https_request(req)));
        ok_json(resp, {{"ok", true}, {"relogin", true}});
        return true;
    }

    if (req.path == "/api/admin/rating") {
        if (req.method == "GET") {
            std::shared_lock lk(store_.mutex());
            ok_json(resp, {
                {"all", {"all_ages", "R18", "AI", "Coser"}},
                {"switchable", {"all_ages", "R18", "AI", "Coser"}},
                {"gated", {"R18", "Coser"}},
                {"selected", store_.admin_.has_rating_tags
                    ? json(core::normalize_rating_selection(store_.admin_.rating_tags, false, true))
                    : json::array({"all_ages", "R18", "AI", "Coser"})},
                {"defaulted", !store_.admin_.has_rating_tags},
            });
            return true;
        } else if (req.method == "POST") {
            auto body = parse_json_body(req);
            std::vector<std::string> tags;
            if (body.contains("tags") && body["tags"].is_array()) {
                for (const auto& t : body["tags"]) {
                    if (!t.is_string()) continue;
                    const auto choice = core::canonical_rating_choice(t.get<std::string>());
                    if (!choice.empty() && std::find(tags.begin(), tags.end(), choice) == tags.end()) {
                        tags.push_back(choice);
                    }
                }
            }
            if (tags.empty()) { err_json(resp, 400, "请至少选择一个显示类别"); return true; }
            std::unique_lock lk(store_.mutex());
            store_.admin_.rating_tags = std::move(tags);
            store_.admin_.has_rating_tags = true;
            store_.save_admin_locked();
            ok_json(resp, {{"ok", true}, {"ratingTags", store_.admin_.rating_tags}});
            return true;
        }
    }

    if (req.path == "/api/admin/backgrounds") {
        if (req.method == "GET") {
            std::shared_lock lk(store_.mutex());
            json arr = json::array();
            for (const auto& b : store_.backgrounds_) {
                arr.push_back({
                    {"id", b.id}, {"fileName", b.file_name}, {"label", b.label},
                    {"addedUtc", b.added_utc}, {"bytes", b.bytes},
                    {"url", "/bg/" + b.id + "/960.jpg"},
                    {"current", b.id == store_.settings_.background_id},
                });
            }
            ok_json(resp, arr);
            return true;
        }
    }

    if (req.path == "/api/admin/backgrounds/from-image" && req.method == "POST") {
        auto body = parse_json_body(req);
        std::string iid = body.value("id", "");
        std::string label_in = body.value("label", "");
        core::ImageItem item_copy;
        {
            std::shared_lock lk(store_.mutex());
            auto idx = store_.id_to_idx_.find(iid);
            if (idx == store_.id_to_idx_.end()) { err_json(resp, 400, "图片不存在"); return true; }
            item_copy = store_.images_[idx->second];
        }
        fs::path src = store_.paths().source_root / path_from_utf8(item_copy.path);
        std::error_code ec;
        if (!fs::is_regular_file(src, ec)) { err_json(resp, 400, "图片文件不存在"); return true; }
        std::string bg_id = crypto::random_hex(8);
        std::string file_name = "bg-" + bg_id + ".jpg";
        fs::path dst = store_.paths().bg_dir / file_name;
        int width = std::min(1920, std::max(960, item_copy.width > 0 ? item_copy.width : 1600));
        // 按 docs/dev/api.md 的契约，从图库生成背景图时需输出虚化副本。
        if (!img::generate_thumbnail_jpeg(utf8_path(src), utf8_path(dst), width, 86, true)) {
            err_json(resp, 500, "生成背景图失败（图片可能已损坏）");
            return true;
        }
        int64_t bytes = static_cast<int64_t>(fs::file_size(dst, ec));
        core::BackgroundItem bi;
        bi.id = bg_id;
        bi.file_name = file_name;
        bi.source_path = item_copy.path;
        bi.label = label_in.empty() ? ("来自图库 · " + item_copy.file_name()) : label_in;
        bi.added_utc = core::now_utc_iso();
        bi.bytes = bytes;
        {
            std::unique_lock lk(store_.mutex());
            store_.backgrounds_.push_back(bi);
            store_.settings_.background_id = bi.id;
            store_.save_backgrounds_locked();
            store_.save_settings_locked();
        }
        ok_json(resp, {{"ok", true}, {"id", bi.id}, {"url", "/bg/" + bi.id + "/1600.jpg"}, {"bytes", bi.bytes}});
        return true;
    }

    if (req.path == "/api/admin/invite-code" && req.method == "GET") {
        ok_json(resp, store_.ensure_invite_code());
        return true;
    }

    if (req.path == "/api/admin/users" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        std::string rhash = store_.review_rules_hash_locked();
        json arr = json::array();
        int banned = 0;
        for (const auto& u : store_.users_) {
            if (u.banned) ++banned;
            arr.push_back({
                {"id", u.id}, {"username", u.username},
                {"email", nullable_str(u.email)}, {"emailVerified", u.email_verified},
                {"bio", u.bio},
                {"createdUtc", u.created_utc},
                {"lastLoginUtc", nullable_str(u.last_login_utc)},
                {"banned", u.banned},
                {"banReason", nullable_str(u.ban_reason)},
                {"bannedUtc", nullable_str(u.banned_utc)},
                {"likesGiven", u.liked_ids.size()},
                {"ratingUnlocked", u.rating_unlocked},
                {"ratingUnlockedUtc", nullable_str(u.rating_unlocked_utc)},
                {"passwordResetUtc", nullable_str(u.password_reset_utc)},
                {"reviewPermissions", u.review_permissions},
                {"rulesAcked", !u.rules_ack_hash.empty() && u.rules_ack_hash == rhash},
                {"rulesAckUtc", nullable_str(u.rules_ack_utc)},
            });
        }
        ok_json(resp, {
            {"total", store_.users_.size()}, {"banned", banned},
            {"banDeleteCooldownMinutes", 60}, {"maxBioLength", 20}, {"maxBanReasonLength", 200},
            {"users", arr},
        });
        return true;
    }

    if (req.path == "/api/admin/review" && req.method == "GET") {
        bool hist = req.query_param("history") == "true";
        std::shared_lock lk(store_.mutex());
        auto review_image_json = [&](const std::string& image_id) -> json {
            auto it = store_.id_to_idx_.find(image_id);
            if (it == store_.id_to_idx_.end()) return nullptr;
            const auto& im = store_.images_[it->second];
            return {
                {"id", im.id}, {"folder", im.folder}, {"name", im.file_name()},
                {"tags", im.tags}, {"visible", im.visible}, {"thumb", "/img/" + im.id + "/480.jpg"},
            };
        };
        json up = json::array(), sg = json::array(), dl = json::array(), pm = json::array();
        int p_up = 0, p_sg = 0, p_dl = 0, p_pm = 0;
        for (const auto& x : store_.uploads_) {
            if (x.status == "pending") ++p_up;
            if (!hist && x.status != "pending") continue;
            up.push_back({
                {"id", x.id}, {"fileName", x.file_name}, {"size", x.size}, {"width", x.width}, {"height", x.height},
                {"tags", x.tags}, {"username", x.username}, {"userId", x.user_id}, {"createdUtc", x.created_utc},
                {"status", x.status}, {"targetFolder", nullable_str(x.target_folder)},
                {"imageId", nullable_str(x.image_id)}, {"rejectReason", nullable_str(x.reject_reason)},
                {"reviewedBy", nullable_str(x.reviewed_by)}, {"reviewedUtc", nullable_str(x.reviewed_utc)},
                {"fileExists", fs::is_regular_file(store_.pending_upload_path(x.temp_file))},
                {"previewUrl", "/api/admin/review/uploads/" + x.id + "/preview"},
            });
        }
        for (const auto& x : store_.suggestions_) {
            if (x.status == "pending") ++p_sg;
            if (!hist && x.status != "pending") continue;
            auto it = store_.id_to_idx_.find(x.image_id);
            json already = json::array();
            if (it != store_.id_to_idx_.end()) {
                const auto& existing_tags = store_.images_[it->second].tags;
                for (const auto& t : x.tags) {
                    const auto low = core::to_lower_ascii(t);
                    if (std::any_of(existing_tags.begin(), existing_tags.end(),
                                    [&](const std::string& et) { return core::to_lower_ascii(et) == low; })) {
                        already.push_back(t);
                    }
                }
            }
            sg.push_back({
                {"id", x.id}, {"imageId", x.image_id}, {"tags", x.tags}, {"note", nullable_str(x.note)},
                {"username", x.username}, {"userId", x.user_id}, {"createdUtc", x.created_utc},
                {"status", x.status}, {"reviewedBy", nullable_str(x.reviewed_by)},
                {"reviewedUtc", nullable_str(x.reviewed_utc)}, {"rejectReason", nullable_str(x.reject_reason)},
                {"image", review_image_json(x.image_id)},
                {"gone", it == store_.id_to_idx_.end()},
                {"alreadyPresent", std::move(already)},
            });
        }
        for (const auto& x : store_.deletions_) {
            if (x.status == "pending") ++p_dl;
            if (!hist && x.status != "pending") continue;
            dl.push_back({
                {"id", x.id}, {"imageId", x.image_id}, {"username", x.username}, {"userId", x.user_id},
                {"reason", x.reason}, {"createdUtc", x.created_utc}, {"status", x.status},
                {"reviewedBy", nullable_str(x.reviewed_by)}, {"reviewedUtc", nullable_str(x.reviewed_utc)},
                {"rejectReason", nullable_str(x.reject_reason)},
                {"image", review_image_json(x.image_id)},
                {"gone", !store_.id_to_idx_.count(x.image_id)},
            });
        }
        for (const auto& x : store_.permissions_) {
            if (x.status == "pending") ++p_pm;
            if (!hist && x.status != "pending") continue;
            bool user_exists = false;
            json cur_perms = json::array();
            if (const auto* u = store_.find_user_locked(x.user_id)) {
                user_exists = true;
                cur_perms = u->review_permissions;
            }
            pm.push_back({
                {"id", x.id}, {"userId", x.user_id}, {"username", x.username}, {"kinds", x.kinds},
                {"reason", x.reason}, {"createdUtc", x.created_utc}, {"status", x.status},
                {"reviewedBy", nullable_str(x.reviewed_by)}, {"reviewedUtc", nullable_str(x.reviewed_utc)},
                {"rejectReason", nullable_str(x.reject_reason)},
                {"currentPermissions", std::move(cur_perms)},
                {"userExists", user_exists},
            });
        }
        ok_json(resp, {
            {"uploads", up}, {"suggestions", sg}, {"deletions", dl}, {"permissions", pm},
            {"pendingUploads", p_up}, {"pendingSuggestions", p_sg},
            {"pendingDeletions", p_dl}, {"pendingPermissions", p_pm},
        });
        return true;
    }

    if (req.path == "/api/admin/review-rules" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        std::string rhash = store_.review_rules_hash_locked();
        int granted = 0, acked = 0;
        for (const auto& u : store_.users_) {
            if (!u.review_permissions.empty()) {
                ++granted;
                if (u.rules_ack_hash == rhash) ++acked;
            }
        }
        ok_json(resp, {
            {"tag", store_.effective_tag_rules_locked()},
            {"upload", store_.effective_upload_rules_locked()},
            {"tagDefault", core::Store::default_tag_rules()},
            {"uploadDefault", core::Store::default_upload_rules()},
            {"tagCustom", store_.settings_.tag_rules},
            {"uploadCustom", store_.settings_.upload_rules},
            {"hash", rhash}, {"minLength", 10}, {"maxLength", 2000},
            {"granted", granted}, {"acknowledged", acked},
        });
        return true;
    }

    return false;
}

} // namespace sakura::api
