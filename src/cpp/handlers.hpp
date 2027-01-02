#pragma once

#include "http_server.hpp"
#include "security_shield.hpp"
#include "store.hpp"

#include <deque>
#include <mutex>
#include <string_view>

namespace sakura::api {

class Router {
public:
    explicit Router(core::Store& store);
    void dispatch(const http::Request& req, http::Response& resp);

private:
    struct Identity {
        bool is_admin = false;
        std::string admin_csrf;
        int64_t admin_exp = 0;
        std::string user_id;
        std::string username;
        std::string user_salt;
        std::string user_sid;
        bool human_verified = true;
        bool site_unlocked = false;
        std::string unlock_sid;
        std::unordered_set<std::string> unlocked_folders;
        std::vector<std::string> unlocked_folder_order;
    };

    Identity resolve_identity(const http::Request& req);
    static bool is_native_client_request(const http::Request& req);
    static bool should_echo_native_token(const http::Request& req, std::string_view cookie_name);
    static std::string extract_bearer_token(const http::Request& req);
    static std::string extract_user_token(const http::Request& req);
    static std::string extract_site_unlock_token(const http::Request& req);
    static std::string extract_vault_token(const http::Request& req);
    void resolve_rating(const Identity& id, bool& unrestricted, std::unordered_set<std::string>& allowed);
    bool require_admin(const http::Request& req, http::Response& resp, Identity& id, bool check_csrf);
    bool require_user(http::Response& resp, const Identity& id, bool allow_unverified = false);
    std::string media_session_fp(const Identity& id) const;
    void sign_card_urls_locked(nlohmann::json& card, const Identity& id, bool site_locked, const std::string& sign_key) const;
    void sign_cards_array(nlohmann::json& items, const Identity& id) const;
    bool verify_media_signature(const http::Request& req, const Identity& id, const std::string& img_id, const std::string& sign_key) const;
    bool encrypt_media_file_to_response(const http::Request& req, http::Response& resp, const Identity& id,
                                        const std::string& sign_key, const std::string& file_path,
                                        const std::string& orig_mime) const;
    bool enforce_restricted_media_quota(const http::Request& req, http::Response& resp, const Identity& id, std::string_view kind);

    // 路由分区
    bool handle_media(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_visitor(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_user(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_user_auth(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_user_social(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_user_account(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_user_submissions(const http::Request& req, http::Response& resp, const Identity& id);
    bool require_community_access(http::Response& resp, const Identity& id);
    void issue_user_session(const http::Request& req, http::Response& resp, const std::string& signing_key,
                            const std::string& uid, const std::string& username, const std::string& email_disp,
                            bool email_verified, const std::string& created_utc, const std::string& salt);
    bool handle_admin(const http::Request& req, http::Response& resp, Identity& id);
    bool handle_admin_auth_and_worker(const http::Request& req, http::Response& resp, Identity& id);
    bool handle_admin_library_meta(const http::Request& req, http::Response& resp, const Identity& id);
    bool handle_admin_site_and_users(const http::Request& req, http::Response& resp, const Identity& id);
    void handle_static(const http::Request& req, http::Response& resp, const Identity& id);

    struct LoginAttempts {
        std::deque<int64_t> failures;
        int64_t locked_until = 0;
    };
    std::mutex auth_mutex_;
    std::unordered_map<std::string, LoginAttempts> attempts_;
    std::unordered_map<std::string, int64_t> admin_revoked_;
    std::unordered_map<std::string, int64_t> user_revoked_;
    sec::IpClassifier ip_classifier_;
    sec::HumanCaptchaManager captcha_mgr_;
    sec::SlidingRateLimiter rate_limiter_;
    sec::SlidingRateLimiter media_limiter_;
    sec::EmailVerifyManager email_verify_mgr_;
    core::Store& store_;
};

} // namespace sakura::api
