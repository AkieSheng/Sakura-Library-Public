#pragma once

#include "crypto.hpp"
#include "http_server.hpp"
#include "security_shield.hpp"
#include "store.hpp"
#include "util.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>
#include <string_view>

namespace sakura::api {

using json = nlohmann::json;

inline json parse_json_body(const http::Request& req) {
    if (req.body.empty()) return json::object();
    return json::parse(req.body).get<json::object_t>();
}

inline std::string sanitize_filename(const std::string& raw) {
    std::string out;
    for (char c : raw) {
        if (c == '/' || c == '\\' || c == '\0' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            out.push_back('_');
        } else {
            out.push_back(c);
        }
    }
    while (!out.empty() && out.front() == '.') out.erase(out.begin());
    return out.empty() ? ("upload_" + crypto::random_hex(4) + ".jpg") : out;
}

inline int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

inline std::string unix_to_utc_iso(int64_t sec) {
    const auto t = static_cast<std::time_t>(sec);
    std::tm tm{};
#ifdef _WIN32
    if (gmtime_s(&tm, &t) != 0) return {};
#else
    if (!gmtime_r(&t, &tm)) return {};
#endif
    char buf[32]{};
    return std::string(buf, std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm));
}

inline bool is_https_request(const http::Request& req) {
    std::string xfp = core::to_lower_ascii(req.header("x-forwarded-proto"));
    if (xfp == "https") return true;
    return req.header("cf-visitor").find("https") != std::string::npos;
}

inline std::string make_cookie(const std::string& name, const std::string& val, int max_age_sec, bool secure = false) {
    std::string out = name + "=" + val + "; Path=/; HttpOnly; SameSite=Lax; Max-Age=" + std::to_string(max_age_sec);
    if (secure) out += "; Secure";
    return out;
}

inline void clear_cf_clearance_cookies(const http::Request& req, http::Response& resp) {
    const bool https = is_https_request(req);
    const std::string attrs = std::string("; Path=/; Max-Age=0; Expires=Thu, 01 Jan 1970 00:00:00 GMT; HttpOnly") +
                              (https ? "; Secure; SameSite=None" : "; SameSite=Lax");
    resp.add_header("Set-Cookie", "cf_clearance=" + attrs);
    std::string host = req.header("host");
    auto colon = host.find(':');
    if (colon != std::string::npos) host = host.substr(0, colon);
    if (host.find('.') != std::string::npos &&
        host.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") == std::string::npos) {
        resp.add_header("Set-Cookie", "cf_clearance=" + attrs + "; Domain=." + host);
        if (host.starts_with("www.") && host.size() > 4) {
            resp.add_header("Set-Cookie", "cf_clearance=" + attrs + "; Domain=." + host.substr(4));
        }
    }
}

inline bool env_enabled(const char* name, bool def_val) {
    const char* v = std::getenv(name);
    if (!v || !*v) return def_val;
    return std::string(v) != "0";
}

inline std::string env_str(const char* name, const std::string& def_val) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : def_val;
}

inline json ip_risk_json(const sec::IpRiskInfo& r) {
    return {
        {"category", r.category},
        {"label", r.label},
        {"asn", r.asn},
        {"org", r.org},
        {"rirCountry", r.rir_country},
        {"edgeCountry", r.edge_country},
    };
}

inline void ok_json(http::Response& resp, const json& j, int code = 200) {
    resp.json(code, j.dump());
    resp.set_header("Cache-Control", "no-store");
    resp.set_header("CDN-Cache-Control", "no-store");
    resp.set_header("Cloudflare-CDN-Cache-Control", "no-store");
}

inline void err_json(http::Response& resp, int code, const std::string& msg, bool need_login = false) {
    json j = {{"error", msg}};
    if (need_login) j["needLogin"] = true;
    resp.json(code, j.dump());
    resp.set_header("Cache-Control", "no-store");
    resp.set_header("CDN-Cache-Control", "no-store");
    resp.set_header("Cloudflare-CDN-Cache-Control", "no-store");
}

inline std::string user_signing_key(const std::string& session_key) {
    return crypto::sha256_hex("user-session|" + session_key);
}

inline std::string resolved_client_ip(const http::Request& req) {
    if (!sakura::util::is_loopback_ip(req.remote_ip)) return req.remote_ip;
    auto cf_ip = req.header("cf-connecting-ip");
    if (!cf_ip.empty()) return cf_ip;
    auto xff = req.header("x-forwarded-for");
    if (!xff.empty()) {
        auto first = sakura::util::trim(std::string_view(xff).substr(0, xff.find(',')));
        if (!first.empty()) return first;
    }
    return req.remote_ip;
}

inline std::string normalize_newlines_trim(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '\r') {
            if (i + 1 < raw.size() && raw[i + 1] == '\n') ++i;
            out.push_back('\n');
        } else {
            out.push_back(raw[i]);
        }
    }
    return sakura::util::trim(out);
}

inline std::string normalize_bio(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    bool in_ws = true;
    for (unsigned char c : raw) {
        if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
            if (!in_ws) { out.push_back(' '); in_ws = true; }
        } else {
            out.push_back(static_cast<char>(c));
            in_ws = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

inline json nullable_str(const std::string& s) {
    return s.empty() ? json(nullptr) : json(s);
}

} // namespace sakura::api
