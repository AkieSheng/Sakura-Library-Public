#include "handlers.hpp"
#include "image_ops.hpp"
#include "paths.hpp"
#include "review_routes.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace fs = std::filesystem;

namespace sakura::api {

static json community_ratings(const core::ImageItem& image) {
    json tags = json::array();
    for (const auto& tag : image.tags) {
        const auto lower = core::to_lower_ascii(tag);
        if (lower == "r18" || lower == "coser" || lower == "cos") tags.push_back(tag);
    }
    return tags;
}

enum class CommunityVis { Visible, Blurred, Hidden };

static CommunityVis classify_community_visibility(const core::ImageItem& im, bool unrestricted,
                                                  const std::unordered_set<std::string>& allowed) {
    if (core::image_allowed_by_rating(im, unrestricted, allowed)) return CommunityVis::Visible;
    if (unrestricted) return CommunityVis::Hidden;
    bool has_disallowed_sens = false;
    bool has_disallowed_ai = false;
    const bool allow_ai = allowed.contains("ai");
    for (const auto& tag : im.tags) {
        const auto lower = core::to_lower_ascii(tag);
        if (lower == "ai" && !allow_ai) has_disallowed_ai = true;
        if ((lower == "r18" || lower == "coser" || lower == "cos") && !allowed.contains(lower == "cos" ? "coser" : lower)) {
            has_disallowed_sens = true;
        }
    }
    // 社区保留 R18/Coser 的打码占位卡片，但严格隐藏未开启的 AI 或全年龄类别，防止绕过分级筛选。
    return (has_disallowed_sens && !has_disallowed_ai) ? CommunityVis::Blurred : CommunityVis::Hidden;
}

bool Router::require_community_access(http::Response& resp, const Identity& id) {
    return id.is_admin || require_user(resp, id);
}

void Router::issue_user_session(const http::Request& req, http::Response& resp, const std::string& signing_key,
                                const std::string& uid, const std::string& username, const std::string& email_disp,
                                bool email_verified, const std::string& created_utc, const std::string& salt) {
    const auto risk = ip_classifier_.classify(resolved_client_ip(req), trusted_cf_country(req));
    const bool need_hv = risk.requires_human_verify();
    const json payload = {{"role", "user"}, {"uid", uid}, {"sid", crypto::random_hex(16)},
                          {"exp", unix_now() + 30 * 86400}, {"version", salt}, {"hv", !need_hv}};
    const std::string token = crypto::sign_token(signing_key, payload.dump());
    resp.add_header("Set-Cookie", make_cookie("sakura_user", token, 30 * 86400, is_https_request(req)));
    json body = {
        {"ok", true}, {"authenticated", true},
        {"user", {{"id", uid}, {"username", username}, {"email", nullable_str(email_disp)},
                  {"emailVerified", email_verified}, {"createdUtc", created_utc}}},
        {"humanVerifyRequired", need_hv},
        {"ipRisk", ip_risk_json(risk)},
    };
    if (should_echo_native_token(req, "")) body["token"] = token;
    ok_json(resp, std::move(body));
}

bool Router::handle_user(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.method == "POST" && req.header("x-review-action") != "1" &&
        (req.path == "/api/user/like" ||
         req.path == "/api/user/rating" ||
         req.path == "/api/user/tag-suggestion" ||
         req.path == "/api/user/upload" ||
         req.path == "/api/user/review-permission" || req.path == "/api/user/review-rules" ||
         req.path == "/api/user/moderation" || req.path == "/api/user/image-tags" ||
         req.path == "/api/user/direct-upload" ||
         req.path == "/api/user/profile" || req.path == "/api/user/password" ||
         req.path == "/api/user/email/bind" ||
         req.path == "/api/user/unlock" || req.path == "/api/user/delete-suggestion")) {
        err_json(resp, 403, "请从本站提交操作");
        return true;
    }
    // 机房/广播 IP 尚未完成二次人机验证前，审核队列读取及所有审核与直改写接口在服务端强制拦截
    const bool need_hv_write = req.method == "POST" &&
        (req.path == "/api/user/review-permission" || req.path == "/api/user/review-rules" ||
         req.path == "/api/user/moderation" || req.path == "/api/user/image-tags" ||
         req.path == "/api/user/direct-upload");
    const bool need_hv_mod_read = req.method == "GET" &&
        (req.path == "/api/user/moderation" || req.path.starts_with("/api/user/moderation/uploads/"));
    if (!id.user_id.empty() && !id.human_verified && (need_hv_write || need_hv_mod_read)) {
        ok_json(resp, {
            {"error", "检测到当前网络为机房或广播 IP，请先完成人机验证"},
            {"needHumanVerify", true},
        }, 403);
        return true;
    }
    if (review_routes(store_, req, resp, id.user_id, false)) return true;

    return handle_user_auth(req, resp, id) ||
           handle_user_social(req, resp, id) ||
           handle_user_account(req, resp, id) ||
           handle_user_submissions(req, resp, id);
}

bool Router::handle_user_auth(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.path == "/api/user/session" && req.method == "GET") {
        std::shared_lock lk(store_.mutex());
        if (id.user_id.empty()) {
            ok_json(resp, {
                {"authenticated", false}, {"isAdmin", id.is_admin}, {"user", nullptr},
                {"likesGiven", 0}, {"ratingTags", json::array({"all_ages"})}, {"ratingUnlocked", false},
                {"bio", ""}, {"reviewPermissions", json::array()},
                {"reviewActive", json::array()}, {"reviewRulesPending", false},
                {"humanVerifyRequired", false}, {"ipRisk", nullptr},
            });
            return true;
        }
        const core::UserAccount* u = store_.find_user_locked(id.user_id);
        if (!u) { ok_json(resp, {{"authenticated", false}, {"isAdmin", id.is_admin}}); return true; }
        std::string rhash = store_.review_rules_hash_locked();
        bool acked = !u->rules_ack_hash.empty() && u->rules_ack_hash == rhash;
        bool pending = !u->review_permissions.empty() && !acked;
        json resp_j = {
            {"authenticated", true},
            {"isAdmin", id.is_admin},
            {"user", {{"id", u->id}, {"username", u->username},
                      {"email", nullable_str(u->email)}, {"emailVerified", u->email_verified},
                      {"createdUtc", u->created_utc}}},
            {"likesGiven", u->liked_ids.size()},
            {"ratingTags", core::normalize_rating_selection(u->rating_tags, !u->has_rating_scope, u->rating_unlocked)},
            {"ratingUnlocked", u->rating_unlocked},
            {"bio", u->bio},
            {"reviewPermissions", u->review_permissions},
            {"reviewActive", acked ? json(u->review_permissions) : json::array()},
            {"reviewRulesPending", pending},
            {"humanVerifyRequired", !id.human_verified},
        };
        lk.unlock();
        if (!id.human_verified) {
            resp_j["ipRisk"] = ip_risk_json(ip_classifier_.classify(resolved_client_ip(req), trusted_cf_country(req)));
        } else {
            resp_j["ipRisk"] = nullptr;
        }
        ok_json(resp, resp_j);
        return true;
    }

    if (req.path == "/api/user/captcha/new" && req.method == "POST") {
        if (!require_user(resp, id, true)) return true;
        auto payload = captcha_mgr_.create_challenge(id.user_id, resolved_client_ip(req));
        ok_json(resp, {
            {"ok", true},
            {"challengeId", payload.challenge_id},
            {"prompt", payload.prompt},
            {"targetLabel", payload.target_label},
            {"tiles", payload.tiles_data_uri},
            {"powSalt", payload.pow_salt},
            {"powBits", payload.pow_bits},
            {"minMs", payload.min_ms},
        });
        return true;
    }

    if (req.path == "/api/user/captcha/verify" && req.method == "POST") {
        if (!require_user(resp, id, true)) return true;
        auto body = parse_json_body(req);
        std::string cid = body.value("challengeId", "");
        std::string pow_nonce = body.value("powNonce", "");
        std::vector<int> selected;
        if (body.contains("selected") && body["selected"].is_array()) {
            for (const auto& v : body["selected"]) {
                if (v.is_number_integer()) selected.push_back(v.get<int>());
            }
        }
        auto vr = captcha_mgr_.verify(id.user_id, resolved_client_ip(req), cid, selected, pow_nonce);
        if (!vr.ok) {
            ok_json(resp, {{"ok", false}, {"error", vr.error}, {"retry", vr.retryable}}, 400);
            return true;
        }
        std::string key;
        {
            std::shared_lock lk(store_.mutex());
            key = effective_user_signing_key(store_.admin_);
        }
        json tok_payload = {{"role", "user"}, {"uid", id.user_id}, {"sid", crypto::random_hex(16)},
                            {"exp", unix_now() + 30 * 86400}, {"version", id.user_salt}, {"hv", true}};
        const std::string token = crypto::sign_token(key, tok_payload.dump());
        resp.add_header("Set-Cookie", make_cookie("sakura_user", token, 30 * 86400, is_https_request(req)));
        json out = {{"ok", true}, {"verified", true}};
        if (should_echo_native_token(req, "sakura_user")) out["token"] = token;
        ok_json(resp, std::move(out));
        return true;
    }

    if (req.path == "/api/user/access" && req.method == "GET") {
        ok_json(resp, {
            {"allowed", !id.user_id.empty() || id.is_admin},
            {"asUser", !id.user_id.empty()},
            {"asAdmin", id.is_admin},
            {"username", id.username},
        });
        return true;
    }

    if (req.path == "/api/user/email/start" && req.method == "POST") {
        auto body = parse_json_body(req);
        const std::string raw_email = body.value("email", "");
        const std::string purpose = body.value("purpose", "register");
        if (purpose != "register" && purpose != "login" && purpose != "reset" && purpose != "bind") {
            err_json(resp, 400, "无效的验证用途");
            return true;
        }
        if (purpose == "bind" && !require_user(resp, id)) return true;
        auto chk = sec::validate_and_normalize_email(raw_email);
        if (!chk.ok) {
            err_json(resp, 400, chk.error);
            return true;
        }
        bool exists = false;
        bool owned_by_other = false;
        bool already_bound_self = false;
        {
            std::shared_lock lk(store_.mutex());
            for (const auto& u : store_.users_) {
                if (u.email_normalized.empty() || u.email_normalized != chk.normalized_email) continue;
                exists = true;
                if (purpose == "bind") {
                    if (u.id != id.user_id) owned_by_other = true;
                    else if (u.email_verified) already_bound_self = true;
                }
                break;
            }
        }
        if (purpose == "bind") {
            if (owned_by_other) {
                err_json(resp, 400, "该邮箱已被其他账号绑定");
                return true;
            }
            if (already_bound_self) {
                err_json(resp, 400, "当前账号已绑定该邮箱");
                return true;
            }
        } else {
            if (purpose == "register" && exists) {
                err_json(resp, 400, "该邮箱已注册，请直接登录或找回口令");
                return true;
            }
            if ((purpose == "login" || purpose == "reset") && !exists) {
                err_json(resp, 400, "该邮箱尚未绑定账号");
                return true;
            }
            // 封禁状态与私有原因仅在邮箱归属验证通过后的 login / reset-password 分支核查，防止未认证枚举。
        }
        const std::string verify_addr = env_str("SAKURA_VERIFY_EMAIL", "verify@akie.dpdns.org");
        auto ch = email_verify_mgr_.start_challenge(chk.normalized_email, chk.display_email,
                                                    purpose, resolved_client_ip(req), verify_addr);
        if (!ch.ok) {
            if (ch.retry_after_sec > 0) resp.set_header("Retry-After", std::to_string(ch.retry_after_sec));
            err_json(resp, 429, ch.error);
            return true;
        }
        const std::string subject = "Sakura Verify " + ch.code;
        const std::string mail_body = "Sakura Library Verification Code: " + ch.code +
                                      "\n请直接点击发送本邮件，系统将在 10~20 秒内自动完成邮箱验证。";
        const std::string mailto = "mailto:" + verify_addr +
                                   "?subject=" + sakura::util::url_encode(subject) +
                                   "&body=" + sakura::util::url_encode(mail_body);
        ok_json(resp, {
            {"ok", true},
            {"challengeId", ch.challenge_id},
            {"code", ch.code},
            {"verifyAddress", ch.verify_address},
            {"email", ch.display_email},
            {"provider", chk.provider},
            {"purpose", ch.purpose},
            {"expiresInSec", ch.expires_in_sec},
            {"mailtoUrl", mailto},
        });
        return true;
    }

    if (req.path == "/api/user/email/bind" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        auto chk = sec::validate_and_normalize_email(body.value("email", ""));
        if (!chk.ok) { err_json(resp, 400, chk.error); return true; }
        const std::string cid = body.value("challengeId", "");
        {
            std::shared_lock lk(store_.mutex());
            for (const auto& u : store_.users_) {
                if (u.id != id.user_id && !u.email_normalized.empty() && u.email_normalized == chk.normalized_email) {
                    err_json(resp, 400, "该邮箱已被其他账号绑定");
                    return true;
                }
            }
        }
        std::string verr;
        if (!email_verify_mgr_.consume_verified(cid, chk.normalized_email, "bind", verr)) {
            err_json(resp, 400, verr);
            return true;
        }
        std::string uname, created;
        core::UsersSnapshot users_snap;
        {
            std::unique_lock lk(store_.mutex());
            for (const auto& u : store_.users_) {
                if (u.id != id.user_id && !u.email_normalized.empty() && u.email_normalized == chk.normalized_email) {
                    err_json(resp, 400, "该邮箱已被其他账号绑定");
                    return true;
                }
            }
            auto it = std::find_if(store_.users_.begin(), store_.users_.end(),
                                   [&](const auto& u) { return u.id == id.user_id; });
            if (it == store_.users_.end()) {
                err_json(resp, 404, "账号不存在");
                return true;
            }
            it->email = chk.display_email;
            it->email_normalized = chk.normalized_email;
            it->email_verified = true;
            uname = it->username;
            created = it->created_utc;
            users_snap = store_.snapshot_users_locked();
        }
        store_.flush_users_snapshot(users_snap);
        ok_json(resp, {
            {"ok", true},
            {"user", {{"id", id.user_id}, {"username", uname},
                      {"email", chk.display_email}, {"emailVerified", true},
                      {"createdUtc", created}}},
        });
        return true;
    }

    if (req.path == "/api/user/email/status" && req.method == "GET") {
        const std::string cid = req.query_param("challengeId");
        auto st = email_verify_mgr_.status(cid);
        if (!st.found) {
            ok_json(resp, {{"ok", true}, {"verified", false}, {"expired", true}});
            return true;
        }
        ok_json(resp, {
            {"ok", true},
            {"verified", st.verified && !st.consumed && !st.expired},
            {"expired", st.expired || st.consumed},
            {"email", st.display_email},
            {"purpose", st.purpose},
        });
        return true;
    }

    if (req.path == "/api/user/reset-password" && req.method == "POST") {
        auto body = parse_json_body(req);
        auto chk = sec::validate_and_normalize_email(body.value("email", ""));
        if (!chk.ok) { err_json(resp, 400, chk.error); return true; }
        const std::string cid = body.value("challengeId", "");
        const std::string nw = body.value("newPassword", "");
        const std::string cf = body.value("confirmPassword", "");
        if (nw.size() < 6) { err_json(resp, 400, "新口令至少 6 位"); return true; }
        if (nw.size() > 128) { err_json(resp, 400, "新口令过长"); return true; }
        if (nw != cf) { err_json(resp, 400, "两次输入的口令不一致"); return true; }

        std::string verr;
        if (!email_verify_mgr_.consume_verified(cid, chk.normalized_email, "reset", verr)) {
            err_json(resp, 400, verr);
            return true;
        }

        auto [h, s] = crypto::hash_password(nw);
        std::string key, uid, actual_name, created, email_disp;
        {
            std::unique_lock lk(store_.mutex());
            auto it = std::find_if(store_.users_.begin(), store_.users_.end(),
                                   [&](const auto& u) { return u.email_normalized == chk.normalized_email; });
            if (it == store_.users_.end()) {
                err_json(resp, 404, "该邮箱未绑定账号");
                return true;
            }
            if (it->banned) {
                err_json(resp, 403, "账号已被封禁：" + it->ban_reason);
                return true;
            }
            it->password_hash = h;
            it->salt = s;
            it->iterations = crypto::kDefaultPbkdf2Iterations;
            it->password_reset_utc = core::now_utc_iso();
            it->last_login_utc = it->password_reset_utc;
            it->email_verified = true;
            uid = it->id;
            actual_name = it->username;
            created = it->created_utc;
            email_disp = it->email;
            key = effective_user_signing_key(store_.admin_);
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
        }
        issue_user_session(req, resp, key, uid, actual_name, email_disp, true, created, s);
        return true;
    }

    if (req.path == "/api/user/register" && req.method == "POST") {
        auto body = parse_json_body(req);
        const bool require_email = env_enabled("SAKURA_REQUIRE_EMAIL_VERIFY", false);
        const std::string raw_email = body.value("email", "");
        const std::string cid = body.value("challengeId", "");
        const bool using_email = require_email || !raw_email.empty() || !cid.empty();

        sec::EmailCheckResult email_chk;
        if (using_email) {
            email_chk = sec::validate_and_normalize_email(raw_email);
            if (!email_chk.ok) { err_json(resp, 400, email_chk.error); return true; }
        }

        std::string uname = normalize_bio(body.value("username", ""));
        std::string pass = body.value("password", "");
        const bool has_confirm = body.contains("confirmPassword") && body["confirmPassword"].is_string();
        std::string pass2 = has_confirm ? body["confirmPassword"].get<std::string>() : "";
        const size_t ulen = sakura::util::utf8_codepoints(uname);
        if (ulen < 3) { err_json(resp, 400, "用户名至少 3 个字符"); return true; }
        if (ulen > 24) { err_json(resp, 400, "用户名最多 24 个字符"); return true; }
        if (pass.size() < 6) { err_json(resp, 400, "口令至少 6 位"); return true; }
        if (pass.size() > 128) { err_json(resp, 400, "口令过长"); return true; }
        if (has_confirm && pass != pass2) { err_json(resp, 400, "两次输入的口令不一致"); return true; }

        // 先检查用户名与邮箱唯一性，再消费一次性邮箱验证令牌，避免因昵称重复浪费已验证令牌
        {
            std::shared_lock lk(store_.mutex());
            for (const auto& u : store_.users_) {
                if (core::to_lower_ascii(u.username) == core::to_lower_ascii(uname)) {
                    err_json(resp, 400, "这个用户名已经被注册了");
                    return true;
                }
                if (using_email && !u.email_normalized.empty() && u.email_normalized == email_chk.normalized_email) {
                    err_json(resp, 400, "该邮箱已经被注册了");
                    return true;
                }
            }
        }
        if (using_email) {
            std::string verr;
            if (!email_verify_mgr_.consume_verified(cid, email_chk.normalized_email, "register", verr)) {
                err_json(resp, 400, verr);
                return true;
            }
        }

        auto [h, s] = crypto::hash_password(pass);
        std::string key, uid, created;
        {
            std::unique_lock lk(store_.mutex());
            for (const auto& u : store_.users_) {
                if (core::to_lower_ascii(u.username) == core::to_lower_ascii(uname)) {
                    err_json(resp, 400, "这个用户名已经被注册了");
                    return true;
                }
                if (using_email && !u.email_normalized.empty() && u.email_normalized == email_chk.normalized_email) {
                    err_json(resp, 400, "该邮箱已经被注册了");
                    return true;
                }
            }
            core::UserAccount ua;
            ua.id = crypto::random_hex(8);
            ua.username = uname;
            if (using_email) {
                ua.email = email_chk.display_email;
                ua.email_normalized = email_chk.normalized_email;
                ua.email_verified = true;
            }
            ua.password_hash = h;
            ua.salt = s;
            ua.iterations = crypto::kDefaultPbkdf2Iterations;
            ua.created_utc = core::now_utc_iso();
            ua.last_login_utc = ua.created_utc;
            uid = ua.id;
            created = ua.created_utc;
            key = effective_user_signing_key(store_.admin_);
            store_.users_.push_back(std::move(ua));
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
        }
        issue_user_session(req, resp, key, uid, uname, using_email ? email_chk.display_email : "",
                           using_email, created, s);
        return true;
    }

    if (req.path == "/api/user/login" && req.method == "POST") {
        auto body = parse_json_body(req);
        const std::string cid = body.value("challengeId", "");
        const std::string raw_email = body.value("email", "");
        std::string key, uid, actual_name, created, hash, salt, email_disp;
        bool email_verified = false;
        int iterations = 0;

        if (!cid.empty()) {
            // 邮箱反向验证免密快捷登录
            auto chk = sec::validate_and_normalize_email(raw_email);
            if (!chk.ok) { err_json(resp, 400, chk.error); return true; }
            std::string verr;
            if (!email_verify_mgr_.consume_verified(cid, chk.normalized_email, "login", verr)) {
                err_json(resp, 400, verr);
                return true;
            }
            std::unique_lock lk(store_.mutex());
            auto it = std::find_if(store_.users_.begin(), store_.users_.end(),
                                   [&](const auto& u) { return u.email_normalized == chk.normalized_email; });
            if (it == store_.users_.end()) {
                err_json(resp, 401, "该邮箱尚未绑定账号");
                return true;
            }
            if (it->banned) {
                err_json(resp, 403, "账号已被封禁：" + it->ban_reason);
                return true;
            }
            it->last_login_utc = core::now_utc_iso();
            it->email_verified = true;
            uid = it->id;
            actual_name = it->username;
            email_disp = it->email;
            email_verified = true;
            created = it->created_utc;
            salt = it->salt;
            key = effective_user_signing_key(store_.admin_);
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
        } else {
            // 邮箱（或兼容老用户名）+ 口令登录
            std::string account = body.value("account", body.value("email", body.value("username", "")));
            std::string pass = body.value("password", "");
            std::string norm_email;
            if (account.find('@') != std::string::npos) {
                auto chk = sec::validate_and_normalize_email(account);
                if (chk.ok) norm_email = chk.normalized_email;
            }
            const auto name = core::to_lower_ascii(normalize_bio(account));
            {
                std::shared_lock lk(store_.mutex());
                for (const auto& u : store_.users_) {
                    bool match = (!norm_email.empty() && !u.email_normalized.empty() && u.email_normalized == norm_email) ||
                                 (core::to_lower_ascii(u.username) == name);
                    if (!match) continue;
                    uid = u.id;
                    hash = u.password_hash;
                    salt = u.salt;
                    iterations = u.iterations;
                    break;
                }
            }
            if (uid.empty() || !crypto::verify_password(pass, hash, salt, iterations)) {
                err_json(resp, 401, "邮箱/用户名或口令不正确");
                return true;
            }
            std::unique_lock lk(store_.mutex());
            auto it = std::find_if(store_.users_.begin(), store_.users_.end(),
                                   [&](const auto& u) { return u.id == uid; });
            if (it == store_.users_.end() || it->password_hash != hash) {
                err_json(resp, 401, "账号已变更，请重新登录");
                return true;
            }
            if (it->banned) {
                err_json(resp, 403, "账号已被封禁：" + it->ban_reason);
                return true;
            }
            it->last_login_utc = core::now_utc_iso();
            actual_name = it->username;
            email_disp = it->email;
            email_verified = it->email_verified;
            created = it->created_utc;
            key = effective_user_signing_key(store_.admin_);
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
        }
        issue_user_session(req, resp, key, uid, actual_name, email_disp, email_verified, created, salt);
        return true;
    }

    if (req.path == "/api/user/logout" && req.method == "POST") {
        resp.add_header("Set-Cookie", make_cookie("sakura_user", "", 0, is_https_request(req)));
        ok_json(resp, {{"ok", true}});
        return true;
    }

    return false;
}

bool Router::handle_user_social(const http::Request& req, http::Response& resp, const Identity& id) {
    // 点赞仅面向注册用户会话（管理会话独立，不计入用户赞），并由 handle_user 强制校验 X-Review-Action: 1。
    if (req.path == "/api/user/like" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        std::string iid = body.value("id", body.value("imageId", ""));
        if (iid.empty()) { err_json(resp, 400, "缺少图片 id"); return true; }
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        bool liked = false;
        int likes_count = 0;
        core::UsersSnapshot users_snap;
        {
            std::unique_lock lk(store_.mutex());
            auto image = store_.id_to_idx_.find(iid);
            if (image == store_.id_to_idx_.end() || !store_.images_[image->second].visible ||
                !store_.image_allowed_by_folder_locks_locked(store_.images_[image->second], id.is_admin, id.unlocked_folders) ||
                !core::image_allowed_by_rating(store_.images_[image->second], unrestricted, allowed)) {
                err_json(resp, 404, "图片不存在");
                return true;
            }
            if (auto* u = store_.find_user_locked(id.user_id)) {
                auto it = std::find(u->liked_ids.begin(), u->liked_ids.end(), iid);
                if (it != u->liked_ids.end()) { u->liked_ids.erase(it); liked = false; }
                else { u->liked_ids.push_back(iid); liked = true; }
                users_snap = store_.snapshot_users_locked(true);
            }
            likes_count = store_.image_likes_locked(iid);
        }
        store_.flush_users_snapshot(users_snap);
        ok_json(resp, {{"ok", true}, {"id", iid}, {"liked", liked}, {"likes", likes_count}});
        return true;
    }

    if (req.path == "/api/user/likes" && req.method == "GET") {
        auto ids = core::split_tags(req.query_param("ids"));
        if (ids.size() > 300) ids.resize(300);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        json counts = json::object();
        json mine = json::array();
        for (const auto& iid : ids) {
            auto idx = store_.id_to_idx_.find(iid);
            if (idx == store_.id_to_idx_.end()) continue;
            const auto& im = store_.images_[idx->second];
            if ((!im.visible && !id.is_admin) ||
                !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
                !core::image_allowed_by_rating(im, unrestricted, allowed)) {
                continue;
            }
            counts[iid] = store_.image_likes_locked(iid);
            if (store_.user_liked_locked(uptr, iid)) mine.push_back(iid);
        }
        ok_json(resp, {
            {"counts", counts}, {"mine", mine},
            {"authenticated", uptr != nullptr},
            {"myLikesGiven", uptr ? uptr->liked_ids.size() : 0},
        });
        return true;
    }

    if (req.path == "/api/user/leaderboard" && req.method == "GET") {
        int page = std::max(1, sakura::util::parse_int(req.query_param("page"), 1));
        const int page_size = std::clamp(sakura::util::parse_int(req.query_param("pageSize"), 35), 1, 100);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = nullptr;
        int total_likes = 0;
        std::vector<json> user_rows;
        for (const auto& u : store_.users_) {
            if (u.banned) continue;
            if (u.id == id.user_id) uptr = &u;
            total_likes += static_cast<int>(u.liked_ids.size());
            if (!u.liked_ids.empty()) {
                user_rows.push_back({
                    {"username", u.username}, {"likesGiven", u.liked_ids.size()},
                    {"joinedUtc", u.created_utc}, {"isMe", u.id == id.user_id},
                });
            }
        }
        std::sort(user_rows.begin(), user_rows.end(), [](const json& a, const json& b) {
            return a["likesGiven"].get<int>() > b["likesGiven"].get<int>();
        });
        std::vector<std::pair<const core::ImageItem*, int>> ranked;
        for (const auto& im : store_.images_) {
            if (!im.visible || store_.is_folder_locked_locked(im.folder) ||
                !core::image_allowed_by_rating(im, unrestricted, allowed)) continue;
            int lc = store_.image_likes_locked(im.id);
            if (lc >= 1) ranked.emplace_back(&im, lc);
        }
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) {
            if (a.second != b.second) return a.second > b.second;
            return a.first->modified_utc > b.first->modified_utc;
        });
        int total = static_cast<int>(ranked.size());
        int page_count = std::max(1, (total + page_size - 1) / page_size);
        page = std::clamp(page, 1, page_count);
        json items = json::array();
        size_t s = static_cast<size_t>((page - 1) * page_size);
        size_t e = std::min(ranked.size(), s + static_cast<size_t>(page_size));
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        for (size_t i = s; i < e; ++i) {
            json card = store_.image_to_card_locked(*ranked[i].first, uptr, false, {});
            sign_card_urls_locked(card, id, site_locked, sign_key);
            items.push_back(std::move(card));
        }
        ok_json(resp, {
            {"minLikes", 1}, {"total", total}, {"page", page}, {"pageSize", page_size}, {"pageCount", page_count},
            {"items", items}, {"users", user_rows},
            {"myLikesGiven", uptr ? uptr->liked_ids.size() : 0},
            {"totalLikes", total_likes}, {"registeredUsers", store_.users_.size()},
            {"authenticated", uptr != nullptr},
        });
        return true;
    }

    if (req.path.starts_with("/api/user/community/") && req.path.ends_with("/preview") &&
        req.path.size() > 28 && req.method == "GET") {
        if (!require_community_access(resp, id)) return true;
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        const auto upload_id = req.path.substr(20, req.path.size() - 28);
        std::string image_id;
        bool blur = false;
        bool is_restricted = false;
        bool encrypt_restricted = false;
        std::string sign_key;
        {
            std::shared_lock lk(store_.mutex());
            const bool site_locked = store_.is_site_locked_locked();
            encrypt_restricted = store_.settings_.encrypt_restricted_media;
            sign_key = effective_user_signing_key(store_.admin_);
            for (const auto& upload : store_.uploads_) {
                if (upload.id != upload_id || upload.status != "approved") continue;
                auto it = store_.id_to_idx_.find(upload.image_id);
                if (it == store_.id_to_idx_.end()) break;
                const auto& image = store_.images_[it->second];
                if (!image.visible) break;
                if (!store_.image_allowed_by_folder_locks_locked(image, id.is_admin, id.unlocked_folders)) break;
                const auto vis = classify_community_visibility(image, unrestricted, allowed);
                if (vis == CommunityVis::Hidden) break;
                image_id = image.id;
                is_restricted = site_locked || !image.visible ||
                                store_.is_folder_locked_locked(image.folder) ||
                                std::any_of(image.tags.begin(), image.tags.end(), core::is_display_category_tag);
                blur = (vis == CommunityVis::Blurred);
                break;
            }
        }
        resp.set_header("Cache-Control", "private, no-store");
        if (!image_id.empty() && is_restricted && !id.is_admin) {
            if (!blur && !verify_media_signature(req, id, image_id, sign_key)) {
                err_json(resp, 404, "图片不存在");
                return true;
            }
            if (!enforce_restricted_media_quota(req, resp, id, "thumb")) {
                return true;
            }
        }
        const bool want_webp = req.header("accept").find("image/webp") != std::string::npos;
        bool thumb_timeout = false;
        if (!image_id.empty()) resp.file_path = store_.ensure_thumbnail(image_id, 320, blur, want_webp, &thumb_timeout);
        if (thumb_timeout) {
            resp.set_header("Retry-After", "2");
            err_json(resp, 503, "缩略图生成繁忙，请稍后重试");
        } else if (resp.file_path.empty()) {
            resp.text(404, "Not Found");
        } else {
            const std::string orig_mime = img::mime_for_ext(resp.file_path);
            const bool want_enc = !blur && is_restricted && encrypt_restricted && !id.is_admin &&
                (is_https_request(req) || req.query_param("enc") == "1" || req.header("x-sakura-accept-enc") == "1");
            if (want_enc) {
                encrypt_media_file_to_response(req, resp, id, sign_key, resp.file_path, orig_mime);
            } else {
                resp.content_type = orig_mime;
            }
        }
        return true;
    }

    if (req.path == "/api/user/community" && req.method == "GET") {
        if (!require_community_access(resp, id)) return true;
        int page = std::max(1, sakura::util::parse_int(req.query_param("page"), 1));
        const int page_size = std::clamp(sakura::util::parse_int(req.query_param("pageSize"), 35), 1, 100);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        std::vector<json> all;
        std::unordered_set<std::string> contributors;
        for (auto it = store_.uploads_.rbegin(); it != store_.uploads_.rend(); ++it) {
            if (it->status != "approved" || it->image_id.empty()) continue;
            auto idx = store_.id_to_idx_.find(it->image_id);
            if (idx == store_.id_to_idx_.end()) continue;
            const auto& im = store_.images_[idx->second];
            if (!im.visible) continue;
            if (!store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders)) continue;
            const auto vis = classify_community_visibility(im, unrestricted, allowed);
            if (vis == CommunityVis::Hidden) continue;
            const bool blurred = (vis == CommunityVis::Blurred);
            const auto sens = community_ratings(im);
            contributors.insert(it->username);
            json row = store_.image_to_card_locked(im, uptr, id.is_admin, id.unlocked_folders);
            row["uploadId"] = it->id;
            row["username"] = it->username;
            row["submittedUtc"] = it->created_utc;
            row["approvedUtc"] = it->reviewed_utc;
            row["sensitiveTags"] = sens;
            row["blurred"] = blurred;
            std::string preview_url = "/api/user/community/" + it->id + "/preview";
            if (blurred) {
                row["id"] = nullptr;
                for (auto key : {"thumb", "small", "medium", "full",
                                 "sourceUrl", "pixivId", "danbooruId", "artist", "extraFolders"}) {
                    row.erase(key);
                }
                row["name"] = "";
                row["folder"] = "";
                row["tags"] = sens;
            } else {
                sign_card_urls_locked(row, id, site_locked, sign_key);
                if (row.contains("mediaExp") && row.contains("mediaSig")) {
                    preview_url += "?exp=" + std::to_string(row["mediaExp"].get<int64_t>()) +
                                   "&sig=" + row["mediaSig"].get<std::string>();
                }
            }
            row["previewUrl"] = std::move(preview_url);
            all.push_back(std::move(row));
        }
        int total = static_cast<int>(all.size());
        int page_count = std::max(1, (total + page_size - 1) / page_size);
        page = std::clamp(page, 1, page_count);
        json items = json::array();
        size_t s = static_cast<size_t>((page - 1) * page_size);
        size_t e = std::min(all.size(), s + static_cast<size_t>(page_size));
        for (size_t i = s; i < e; ++i) items.push_back(all[i]);
        ok_json(resp, {
            {"total", total}, {"page", page}, {"pageSize", page_size}, {"pageCount", page_count},
            {"contributorCount", contributors.size()}, {"items", items},
        });
        return true;
    }

    if (req.path == "/api/user/favorites" && req.method == "GET") {
        if (!require_user(resp, id)) return true;
        int page = std::max(1, sakura::util::parse_int(req.query_param("page"), 1));
        const int page_size = std::clamp(sakura::util::parse_int(req.query_param("pageSize"), 48), 1, 100);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        std::vector<json> favs;
        if (uptr) {
            for (auto it = uptr->liked_ids.rbegin(); it != uptr->liked_ids.rend(); ++it) {
                auto idx = store_.id_to_idx_.find(*it);
                if (idx == store_.id_to_idx_.end()) continue;
                const auto& im = store_.images_[idx->second];
                if (!im.visible ||
                    !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
                    !core::image_allowed_by_rating(im, unrestricted, allowed)) continue;
                json card = store_.image_to_card_locked(im, uptr, id.is_admin, id.unlocked_folders);
                sign_card_urls_locked(card, id, site_locked, sign_key);
                favs.push_back(std::move(card));
            }
        }
        int total = static_cast<int>(favs.size());
        size_t s = static_cast<size_t>((page - 1) * page_size);
        size_t e = std::min(favs.size(), s + static_cast<size_t>(page_size));
        json items = json::array();
        for (size_t i = s; i < e; ++i) items.push_back(favs[i]);
        ok_json(resp, {{"total", total}, {"page", page}, {"pageSize", page_size}, {"items", items}});
        return true;
    }

    if (req.path == "/api/user/history" && req.method == "GET") {
        if (!require_user(resp, id)) return true;
        auto ids = core::split_tags(req.query_param("ids"));
        if (ids.size() > 150) ids.resize(150);
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        json items = json::array();
        int hidden = 0;
        for (const auto& iid : ids) {
            auto idx = store_.id_to_idx_.find(iid);
            if (idx == store_.id_to_idx_.end()) { ++hidden; continue; }
            const auto& im = store_.images_[idx->second];
            if (!im.visible ||
                !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
                !core::image_allowed_by_rating(im, unrestricted, allowed)) { ++hidden; continue; }
            json card = store_.image_to_card_locked(im, uptr, id.is_admin, id.unlocked_folders);
            sign_card_urls_locked(card, id, site_locked, sign_key);
            items.push_back(std::move(card));
        }
        ok_json(resp, {{"items", items}, {"requested", ids.size()}, {"hiddenOrMissing", hidden}});
        return true;
    }

    return false;
}

bool Router::handle_user_account(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.path == "/api/user/rating") {
        if (id.is_admin && id.user_id.empty() && req.method == "GET") {
            std::shared_lock lk(store_.mutex());
            ok_json(resp, {
                {"locked", false},
                {"all", {"all_ages", "R18", "AI", "Coser"}},
                {"switchable", {"all_ages", "R18", "AI", "Coser"}},
                {"gated", {"R18", "Coser"}},
                {"selected", store_.admin_.has_rating_tags
                    ? json(core::normalize_rating_selection(store_.admin_.rating_tags, false, true))
                    : json::array({"all_ages", "R18", "AI", "Coser"})},
            });
            return true;
        }
        if (!require_user(resp, id)) return true;
        if (req.method == "GET") {
            std::shared_lock lk(store_.mutex());
            if (const auto* u = store_.find_user_locked(id.user_id)) {
                ok_json(resp, {
                    {"all", {"all_ages", "R18", "AI", "Coser"}},
                    {"switchable", {"all_ages", "R18", "AI", "Coser"}},
                    {"gated", {"R18", "Coser"}},
                    {"selected", core::normalize_rating_selection(u->rating_tags, !u->has_rating_scope, u->rating_unlocked)},
                    {"locked", !u->rating_unlocked},
                    {"unlockedUtc", nullable_str(u->rating_unlocked_utc)},
                });
                return true;
            }
        } else if (req.method == "POST") {
            auto body = parse_json_body(req);
            std::unique_lock lk(store_.mutex());
            if (auto* u = store_.find_user_locked(id.user_id)) {
                std::vector<std::string> tags;
                if (body.contains("tags") && body["tags"].is_array()) {
                    for (const auto& t : body["tags"]) {
                        if (!t.is_string()) continue;
                        const auto choice = core::canonical_rating_choice(t.get<std::string>());
                        if (!u->rating_unlocked && (choice == "R18" || choice == "Coser")) {
                            err_json(resp, 403, "R18 与 Coser 需先用邀请码解锁");
                            return true;
                        }
                        if (!choice.empty() && std::find(tags.begin(), tags.end(), choice) == tags.end()) {
                            tags.push_back(choice);
                        }
                    }
                }
                if (tags.empty()) { err_json(resp, 400, "请至少选择一个显示类别"); return true; }
                u->rating_tags = std::move(tags);
                u->has_rating_scope = true;
                auto saved_tags = u->rating_tags;
                auto users_snap = store_.snapshot_users_locked();
                lk.unlock();
                store_.flush_users_snapshot(users_snap);
                ok_json(resp, {{"ok", true}, {"ratingTags", saved_tags}});
                return true;
            }
        }
        err_json(resp, 401, "请先登录", true);
        return true;
    }

    if (req.path == "/api/user/unlock" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        if (!store_.verify_invite_code(body.value("code", ""))) {
            err_json(resp, 400, "邀请码不正确或已过期");
            return true;
        }
        const auto day = store_.ensure_invite_code()["day"].get<std::string>();
        bool already_unlocked = false;
        core::UsersSnapshot users_snap;
        {
            std::unique_lock lk(store_.mutex());
            if (auto* u = store_.find_user_locked(id.user_id)) {
                already_unlocked = u->rating_unlocked;
                if (!u->rating_unlocked) {
                    u->rating_unlocked = true;
                    u->rating_unlocked_utc = core::now_utc_iso();
                    u->rating_unlocked_day = day;
                    users_snap = store_.snapshot_users_locked();
                }
            }
        }
        store_.flush_users_snapshot(users_snap);
        ok_json(resp, {{"ok", true}, {"unlocked", true}, {"alreadyUnlocked", already_unlocked},
                       {"hint", "已解锁限制级内容，请自行勾选显示范围"}});
        return true;
    }

    if (req.path == "/api/user/profile" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        std::unique_lock lk(store_.mutex());
        if (auto* u = store_.find_user_locked(id.user_id)) {
            if (body.contains("username") && body["username"].is_string()) {
                std::string nu = normalize_bio(body["username"].get<std::string>());
                const size_t ulen = sakura::util::utf8_codepoints(nu);
                if (ulen < 3) { err_json(resp, 400, "用户名至少 3 个字符"); return true; }
                if (ulen > 24) { err_json(resp, 400, "用户名最多 24 个字符"); return true; }
                const auto name = core::to_lower_ascii(nu);
                for (const auto& other : store_.users_) {
                    if (other.id != u->id && core::to_lower_ascii(other.username) == name) {
                        err_json(resp, 400, "这个用户名已经被注册了");
                        return true;
                    }
                }
                u->username = nu;
            }
            if (body.contains("bio") && body["bio"].is_string()) {
                std::string nb = normalize_bio(body["bio"].get<std::string>());
                if (sakura::util::utf8_codepoints(nb) > 20) { err_json(resp, 400, "个人简介最多 20 个字符"); return true; }
                u->bio = std::move(nb);
            }
            auto saved_id = u->id;
            auto saved_username = u->username;
            auto saved_bio = u->bio;
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
            ok_json(resp, {{"ok", true}, {"username", saved_username}, {"bio", saved_bio},
                           {"user", {{"id", saved_id}, {"username", saved_username}, {"bio", saved_bio}}}});
            return true;
        }
        err_json(resp, 400, "账号不存在");
        return true;
    }

    if (req.path == "/api/user/password" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        std::string cur = body.value("currentPassword", "");
        std::string nw = body.value("newPassword", "");
        std::string cf = body.value("confirmPassword", "");
        std::string hash, salt;
        int iterations;
        {
            std::shared_lock lk(store_.mutex());
            const auto it = std::ranges::find(store_.users_, id.user_id, &core::UserAccount::id);
            if (it == store_.users_.end()) { err_json(resp, 400, "账号不存在"); return true; }
            hash = it->password_hash;
            salt = it->salt;
            iterations = it->iterations;
        }
        if (!crypto::verify_password(cur, hash, salt, iterations)) {
            err_json(resp, 401, "当前口令不正确");
            return true;
        }
        if (nw.size() < 6) { err_json(resp, 400, "口令至少 6 位"); return true; }
        if (nw.size() > 128) { err_json(resp, 400, "口令过长"); return true; }
        if (nw != cf) { err_json(resp, 400, "两次输入的口令不一致"); return true; }
        auto [new_hash, new_salt] = crypto::hash_password(nw);
        std::string key;
        {
            std::unique_lock lk(store_.mutex());
            const auto it = std::ranges::find(store_.users_, id.user_id, &core::UserAccount::id);
            if (it == store_.users_.end()) { err_json(resp, 400, "账号不存在"); return true; }
            if (it->password_hash != hash) {
                err_json(resp, 409, "口令已变更，请重试");
                return true;
            }
            it->password_hash = std::move(new_hash);
            it->salt = new_salt;
            it->iterations = crypto::kDefaultPbkdf2Iterations;
            key = effective_user_signing_key(store_.admin_);
            auto users_snap = store_.snapshot_users_locked();
            lk.unlock();
            store_.flush_users_snapshot(users_snap);
        }
        // 续签当前会话 Cookie，保证用户自己改密不断线，同时旧设备旧盐令牌立即失效。
        json tok_payload = {{"role", "user"}, {"uid", id.user_id}, {"sid", crypto::random_hex(16)},
                            {"exp", unix_now() + 30 * 86400}, {"version", new_salt}, {"hv", id.human_verified}};
        const std::string token = crypto::sign_token(key, tok_payload.dump());
        resp.add_header("Set-Cookie", make_cookie("sakura_user", token, 30 * 86400, is_https_request(req)));
        json out = {{"ok", true}};
        if (should_echo_native_token(req, "sakura_user")) out["token"] = token;
        ok_json(resp, std::move(out));
        return true;
    }

    return false;
}

bool Router::handle_user_submissions(const http::Request& req, http::Response& resp, const Identity& id) {
    if (req.path == "/api/user/submissions" && req.method == "GET") {
        if (!require_user(resp, id)) return true;
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        std::shared_lock lk(store_.mutex());
        const core::UserAccount* uptr = store_.find_user_locked(id.user_id);
        const bool site_locked = store_.is_site_locked_locked();
        const std::string sign_key = effective_user_signing_key(store_.admin_);
        auto can_view_image = [&](const core::ImageItem& im) {
            return (im.visible || id.is_admin) &&
                   store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) &&
                   core::image_allowed_by_rating(im, unrestricted, allowed);
        };
        json up = json::array(), sg = json::array(), dl = json::array();
        int pending = 0;
        for (auto it = store_.uploads_.rbegin(); it != store_.uploads_.rend(); ++it) {
            if (it->user_id != id.user_id) continue;
            if (it->status == "pending") ++pending;
            json im_j = nullptr;
            bool missing = false;
            bool hidden_by_rating = false;
            if (!it->image_id.empty()) {
                auto idx = store_.id_to_idx_.find(it->image_id);
                if (idx != store_.id_to_idx_.end()) {
                    const auto& im = store_.images_[idx->second];
                    if (can_view_image(im)) {
                        im_j = store_.image_to_card_locked(im, uptr, id.is_admin, id.unlocked_folders);
                        sign_card_urls_locked(im_j, id, site_locked, sign_key);
                    }
                    else hidden_by_rating = true;
                } else {
                    missing = true;
                }
            }
            up.push_back({
                {"id", it->id}, {"fileName", it->file_name}, {"tags", it->tags}, {"status", it->status},
                {"createdUtc", it->created_utc}, {"reviewedUtc", it->reviewed_utc},
                {"targetFolder", it->target_folder}, {"rejectReason", it->reject_reason},
                {"image", im_j}, {"hiddenByRating", hidden_by_rating}, {"imageMissing", missing},
            });
        }
        for (auto it = store_.suggestions_.rbegin(); it != store_.suggestions_.rend(); ++it) {
            if (it->user_id != id.user_id) continue;
            if (it->status == "pending") ++pending;
            std::string iname;
            bool missing = false;
            bool hidden_by_rating = false;
            auto idx = store_.id_to_idx_.find(it->image_id);
            if (idx != store_.id_to_idx_.end()) {
                const auto& im = store_.images_[idx->second];
                if (can_view_image(im)) iname = im.file_name();
                else hidden_by_rating = true;
            } else {
                missing = true;
            }
            sg.push_back({
                {"id", it->id}, {"imageId", it->image_id}, {"imageName", iname},
                {"tags", it->tags}, {"note", it->note}, {"status", it->status},
                {"createdUtc", it->created_utc}, {"reviewedUtc", it->reviewed_utc},
                {"rejectReason", it->reject_reason},
                {"hiddenByRating", hidden_by_rating}, {"imageMissing", missing},
            });
        }
        for (auto it = store_.deletions_.rbegin(); it != store_.deletions_.rend(); ++it) {
            if (it->user_id != id.user_id) continue;
            if (it->status == "pending") ++pending;
            std::string iname;
            auto idx = store_.id_to_idx_.find(it->image_id);
            if (idx != store_.id_to_idx_.end() && can_view_image(store_.images_[idx->second])) {
                iname = store_.images_[idx->second].file_name();
            }
            dl.push_back({
                {"id", it->id}, {"imageId", it->image_id}, {"imageName", iname},
                {"reason", it->reason}, {"status", it->status},
                {"createdUtc", it->created_utc}, {"reviewedUtc", it->reviewed_utc},
                {"rejectReason", it->reject_reason},
            });
        }
        ok_json(resp, {{"uploads", up}, {"suggestions", sg}, {"deletions", dl}, {"pending", pending}});
        return true;
    }

    if (req.path == "/api/user/upload" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        std::unordered_map<std::string, std::string> fields;
        std::vector<http::MultipartFile> files;
        if (!req.parse_multipart(fields, files) || files.empty() || files[0].data.empty()) {
            err_json(resp, 400, "请选择要上传的图片");
            return true;
        }
        auto tags = core::split_tags(fields["tags"]);
        if (tags.empty()) { err_json(resp, 400, "请至少填写一个标签"); return true; }
        if (tags.size() > 10) { err_json(resp, 400, "标签数量须为 1 到 10"); return true; }
        for (auto& tag : tags) {
            if (sakura::util::utf8_codepoints(tag) > 40) { err_json(resp, 400, "单个标签最多 40 个字符"); return true; }
        }
        const auto& f = files[0];
        if (f.data.size() > 64ULL * 1024 * 1024) {
            err_json(resp, 400, "单张图片不能超过 64 MB");
            return true;
        }
        std::string safe = sanitize_filename(f.filename);
        if (!img::is_supported_image_ext(safe)) {
            err_json(resp, 400, "不支持的图片格式（仅支持 jpg / jpeg / png / webp / gif / bmp / jfif）");
            return true;
        }
        {
            std::shared_lock lk(store_.mutex());
            int user_pending = 0, total_pending = 0;
            for (const auto& u : store_.uploads_) {
                if (u.status != "pending") continue;
                ++total_pending;
                if (u.user_id == id.user_id) ++user_pending;
            }
            if (user_pending >= 50 || total_pending >= 500) {
                err_json(resp, 429, "待审上传队列已满，请等待现有投稿审核后再提交");
                return true;
            }
        }
        std::string sid = crypto::random_hex(12);
        std::string temp_name = sid + "_" + safe;
        fs::path dst = store_.paths().review_uploads_dir / path_from_utf8(temp_name);
        {
            std::ofstream ofs(dst, std::ios::binary);
            ofs.exceptions(std::ios::failbit | std::ios::badbit);
            ofs.write(f.data.data(), static_cast<std::streamsize>(f.data.size()));
            ofs.close();
        }
        auto info = img::probe_image(utf8_path(dst));
        if (!info.valid) {
            std::error_code ec;
            fs::remove(dst, ec);
            err_json(resp, 400, "无法识别的图片格式");
            return true;
        }
        core::UploadSubmission sub;
        sub.id = sid;
        sub.file_name = safe;
        sub.temp_file = temp_name;
        sub.size = static_cast<int64_t>(f.data.size());
        sub.width = info.width;
        sub.height = info.height;
        sub.tags = tags;
        sub.username = id.username;
        sub.user_id = id.user_id;
        sub.created_utc = core::now_utc_iso();
        json upload_dto = {
            {"id", sub.id}, {"fileName", sub.file_name}, {"size", sub.size},
            {"width", sub.width}, {"height", sub.height}, {"tags", sub.tags},
            {"status", sub.status}, {"createdUtc", sub.created_utc},
        };
        core::ReviewsSnapshot reviews_snap;
        {
            std::unique_lock lk(store_.mutex());
            store_.uploads_.push_back(std::move(sub));
            reviews_snap = store_.snapshot_reviews_locked();
        }
        store_.flush_reviews_snapshot(reviews_snap);
        ok_json(resp, {{"ok", true}, {"id", sid}, {"upload", std::move(upload_dto)}});
        return true;
    }

    if (req.path == "/api/user/tag-suggestion" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        std::string iid = body.value("imageId", "");
        std::vector<std::string> tags;
        if (body.contains("tags") && body["tags"].is_array()) {
            for (const auto& t : body["tags"]) {
                if (!t.is_string()) continue;
                auto clean = normalize_bio(t.get<std::string>());
                if (clean.empty()) continue;
                if (sakura::util::utf8_codepoints(clean) > 40) { err_json(resp, 400, "单个标签最多 40 个字符"); return true; }
                const auto low = core::to_lower_ascii(clean);
                if (std::none_of(tags.begin(), tags.end(), [&](const auto& ex) {
                    return core::to_lower_ascii(ex) == low;
                })) tags.push_back(std::move(clean));
            }
        }
        if (iid.empty() || tags.empty()) { err_json(resp, 400, "参数不完整"); return true; }
        if (tags.size() > 10) { err_json(resp, 400, "单次最多建议 10 个标签"); return true; }
        std::string note = normalize_newlines_trim(body.value("note", ""));
        if (sakura::util::utf8_codepoints(note) > 500) { err_json(resp, 400, "补充说明最多 500 字"); return true; }
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        json dto;
        {
            std::unique_lock lk(store_.mutex());
            auto idx = store_.id_to_idx_.find(iid);
            if (idx == store_.id_to_idx_.end()) { err_json(resp, 404, "图片不存在"); return true; }
            const auto& im = store_.images_[idx->second];
            if ((!im.visible && !id.is_admin) ||
                !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
                !core::image_allowed_by_rating(im, unrestricted, allowed)) {
                err_json(resp, 404, "图片不存在");
                return true;
            }
            core::TagSuggestion* merged = nullptr;
            int user_pending = 0;
            int total_pending = 0;
            for (auto& existing : store_.suggestions_) {
                if (existing.status != "pending") continue;
                ++total_pending;
                if (existing.user_id != id.user_id) continue;
                ++user_pending;
                if (existing.image_id == iid) {
                    existing.tags = tags;
                    existing.note = note;
                    existing.created_utc = core::now_utc_iso();
                    merged = &existing;
                    break;
                }
            }
            if (!merged) {
                if (user_pending >= 50 || total_pending >= 500) {
                    err_json(resp, 429, "待审标签建议队列已满，请等待现有建议审核后再提交");
                    return true;
                }
                core::TagSuggestion s;
                s.id = crypto::random_hex(12);
                s.image_id = iid;
                s.tags = tags;
                s.note = note;
                s.username = id.username;
                s.user_id = id.user_id;
                s.created_utc = core::now_utc_iso();
                store_.suggestions_.push_back(std::move(s));
                merged = &store_.suggestions_.back();
            }
            dto = {{"id", merged->id}, {"imageId", merged->image_id}, {"tags", merged->tags},
                   {"status", merged->status}, {"createdUtc", merged->created_utc}};
            auto reviews_snap = store_.snapshot_reviews_locked();
            lk.unlock();
            store_.flush_reviews_snapshot(reviews_snap);
        }
        ok_json(resp, {{"ok", true}, {"suggestion", std::move(dto)}});
        return true;
    }

    if (req.path == "/api/user/delete-suggestion" && req.method == "POST") {
        if (!require_user(resp, id)) return true;
        auto body = parse_json_body(req);
        std::string iid = body.value("imageId", "");
        std::string reason = normalize_newlines_trim(body.value("reason", ""));
        const size_t rlen = sakura::util::utf8_codepoints(reason);
        if (iid.empty() || rlen < 5 || rlen > 500) { err_json(resp, 400, "请填写 5 到 500 字理由"); return true; }
        bool unrestricted;
        std::unordered_set<std::string> allowed;
        resolve_rating(id, unrestricted, allowed);
        json dto;
        {
            std::unique_lock lk(store_.mutex());
            auto idx = store_.id_to_idx_.find(iid);
            if (idx == store_.id_to_idx_.end()) { err_json(resp, 404, "图片不存在"); return true; }
            const auto& im = store_.images_[idx->second];
            if ((!im.visible && !id.is_admin) ||
                !store_.image_allowed_by_folder_locks_locked(im, id.is_admin, id.unlocked_folders) ||
                !core::image_allowed_by_rating(im, unrestricted, allowed)) {
                err_json(resp, 404, "图片不存在");
                return true;
            }
            core::DeletionSuggestion* merged = nullptr;
            int user_pending = 0;
            int total_pending = 0;
            for (auto& existing : store_.deletions_) {
                if (existing.status != "pending") continue;
                ++total_pending;
                if (existing.user_id != id.user_id) continue;
                ++user_pending;
                if (existing.image_id == iid) {
                    existing.reason = reason;
                    existing.created_utc = core::now_utc_iso();
                    merged = &existing;
                    break;
                }
            }
            if (!merged) {
                if (user_pending >= 50 || total_pending >= 500) {
                    err_json(resp, 429, "待审下架申请队列已满，请等待现有申请审核后再提交");
                    return true;
                }
                core::DeletionSuggestion s;
                s.id = crypto::random_hex(12);
                s.image_id = iid;
                s.reason = reason;
                s.username = id.username;
                s.user_id = id.user_id;
                s.created_utc = core::now_utc_iso();
                store_.deletions_.push_back(std::move(s));
                merged = &store_.deletions_.back();
            }
            dto = {{"id", merged->id}, {"imageId", merged->image_id}, {"reason", merged->reason},
                   {"status", merged->status}, {"createdUtc", merged->created_utc}};
            auto reviews_snap = store_.snapshot_reviews_locked();
            lk.unlock();
            store_.flush_reviews_snapshot(reviews_snap);
        }
        ok_json(resp, {{"ok", true}, {"request", std::move(dto)}});
        return true;
    }

    return false;
}

} // namespace sakura::api