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
    if (req_host.empty()) return false;
    return core::to_lower_ascii(origin_host) != core::to_lower_ascii(req_host);
}

Router::Router(core::Store& store) : store_(store) {}

Router::Identity Router::resolve_identity(const http::Request& req) {
    Identity id;
    std::string base_key;
    {
        std::shared_lock lk(store_.mutex());
        base_key = store_.admin_.session_key;
    }
    const std::string user_key = user_signing_key(base_key);
    int64_t now = unix_now();

    auto atok = req.cookie("sakura_session");
    auto utok = req.cookie("sakura_user");
    if (!atok.empty() || !utok.empty()) {
        std::lock_guard guard(auth_mutex_);
        if (revoked_.contains(atok)) atok.clear();
        if (revoked_.contains(utok)) utok.clear();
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
                        const auto hv_it = j.find("hv");
                        id.human_verified = (hv_it != j.end() && hv_it->is_boolean()) ? hv_it->get<bool>() : true;
                    }
                }
            }
        }
    }
    return id;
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
        bool matched = false;
        std::string primary;
        // 仅在 DMARC 通过（或 DKIM 通过且信封与头地址完全一致）时采信 headerFrom；
        // SPF 通过只用于确认精确匹配的 envelopeFrom，禁止交叉套用到不同的 headerFrom。
        const bool header_trusted = !lower_header.empty() &&
                                    (dmarc_pass || (dkim_pass && !lower_envelope.empty() && lower_envelope == lower_header));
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
                  << " cc=" << (req.header("cf-ipcountry").empty() ? "-" : req.header("cf-ipcountry"))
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
            const std::string cf_cc = req.header("cf-ipcountry");
            const auto risk = ip_classifier_.classify(cip, cf_cc);
            const bool resolved_attr = (risk.asn != 0 || risk.category != "residential");
            std::string fp_key;
            {
                std::shared_lock lk(store_.mutex());
                fp_key = user_signing_key(store_.admin_.session_key);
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
                    resp.status = 302;
                    resp.body.clear();
                    resp.set_header("Location", req.path.empty() ? "/" : req.path);
                    return;
                }
            }
        }
    }

    // 按真实客户端 IP 进行分层滑动窗口限流（防批量注册、爆破与自动化刷接口）
    if (req.path.rfind("/api/", 0) == 0 && req.path != "/api/health") {
        const std::string cip = resolved_client_ip(req);
        const bool external_ip = !sakura::util::is_loopback_ip(cip);
        int retry_after = 0;
        bool allowed_rate = true;
        if (req.method == "POST" && req.path == "/api/user/register") {
            allowed_rate = rate_limiter_.allow("reg:" + cip, external_ip ? 8 : 120, 3600, retry_after);
        } else if (req.method == "POST" && req.path == "/api/user/email/start") {
            allowed_rate = rate_limiter_.allow("em:" + cip, external_ip ? 20 : 200, 600, retry_after);
        } else if (req.method == "POST" && req.path.rfind("/api/user/captcha/", 0) == 0) {
            allowed_rate = rate_limiter_.allow("cap:" + cip, 40, 60, retry_after);
        } else if (is_write) {
            allowed_rate = rate_limiter_.allow("wr:" + cip, external_ip ? 120 : 600, 60, retry_after);
        } else {
            allowed_rate = rate_limiter_.allow("rd:" + cip, external_ip ? 300 : 1200, 60, retry_after);
        }
        if (!allowed_rate) {
            resp.set_header("Retry-After", std::to_string(retry_after));
            err_json(resp, 429, "请求过于频繁，请稍后再试");
            return;
        }
    }

    Identity id = resolve_identity(req);
    if (handle_media(req, resp, id)) return;

    if (req.method == "POST" && (req.path == "/api/admin/login" || req.path == "/api/user/login")) {
        auto now = unix_now();
        auto key = req.path + ":" + resolved_client_ip(req);
        {
            std::lock_guard guard(auth_mutex_);
            auto it = attempts_.find(key);
            if (it != attempts_.end() && it->second.locked_until > now) {
                resp.set_header("Retry-After", std::to_string(it->second.locked_until - now));
                err_json(resp, 429, "尝试次数过多，请稍后再试");
                return;
            }
        }
        if (req.path == "/api/admin/login") handle_admin(req, resp, id);
        else handle_user(req, resp, id);
        std::lock_guard guard(auth_mutex_);
        if (resp.status == 200) {
            attempts_.erase(key);
        } else {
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
            auto& entry = attempts_[key];
            auto& failures = entry.failures;
            while (!failures.empty() && failures.front() <= now - 600) failures.pop_front();
            failures.push_back(now);
            if (failures.size() >= 8) {
                entry.locked_until = now + 180;
                failures.clear();
            }
        }
        return;
    }
    if (req.method == "POST" && (req.path == "/api/user/logout" || req.path == "/api/admin/logout")) {
        bool admin = req.path == "/api/admin/logout";
        // 与主分支一致：登出豁免 CSRF，避免 CSRF 过期时无法退出，但仍撤销会话令牌。
        if (admin ? id.is_admin : !id.user_id.empty()) {
            std::lock_guard guard(auth_mutex_);
            auto now = unix_now();
            std::erase_if(revoked_, [&](const auto& item) { return item.second <= now; });
            static constexpr size_t kMaxRevokedEntries = 16384;
            if (revoked_.size() >= kMaxRevokedEntries) {
                std::vector<std::pair<int64_t, std::string>> order;
                order.reserve(revoked_.size());
                for (const auto& [tok, exp] : revoked_) order.emplace_back(exp, tok);
                const size_t evict = order.size() / 4;
                std::nth_element(order.begin(), order.begin() + static_cast<std::ptrdiff_t>(evict), order.end());
                for (size_t i = 0; i < evict; ++i) revoked_.erase(order[i].second);
            }
            revoked_[req.cookie(admin ? "sakura_session" : "sakura_user")] = now + (admin ? 7 : 30) * 86400;
        }
    }

    if (req.path == "/api/health" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        int tag_count = static_cast<int>(store_.list_tags_locked(false, true, {}, "").size());
        ok_json(resp, {
            {"ok", true},
            {"images", store_.images_.size()},
            {"tags", tag_count},
            {"revision", store_.revision_},
            {"lastIndexUtc", store_.last_index_utc_},
            {"sourceRoot", utf8_path(store_.paths().source_root)},
            {"sourceFiles", store_.images_.size()},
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
    json folders = json::array();
    for (const auto& [name, stats] : fstats) {
        folders.push_back({{"name", name}, {"count", stats.first}, {"visible", stats.second},
                           {"isSeries", store.is_series_folder_locked(name)}});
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
            ok_json(resp, store_.list_tags(true, true, {}, "", true));
            return true;
        }
        if (req.method == "POST") {
            auto body = parse_json_body(req);
            auto [created, name] = store_.add_extra_tag(body.value("name", ""));
            if (name.empty()) { err_json(resp, 400, "标签名不能为空"); return true; }
            ok_json(resp, {{"ok", true}, {"created", created}, {"name", name}});
            return true;
        }
    }

    if (req.path.starts_with("/api/admin/tags/") && req.method == "DELETE") {
        std::string name = req.path.substr(sizeof("/api/admin/tags/") - 1);
        int removed = store_.delete_tag(name);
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
