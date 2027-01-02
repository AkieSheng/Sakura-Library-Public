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
#include <filesystem>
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
    out.reserve(std::min<size_t>(raw.size(), 180));
    for (unsigned char c : raw) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':' || c == '*' ||
            c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    while (!out.empty() && (out.front() == '.' || out.front() == ' ')) out.erase(out.begin());
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.size() > 180) {
        std::string ext;
        const auto dot = out.rfind('.');
        if (dot != std::string::npos && dot > 0 && out.size() - dot <= 12) {
            ext = out.substr(dot);
            out.resize(dot);
        }
        size_t max_stem = ext.size() < 180 ? (180 - ext.size()) : 160;
        if (out.size() > max_stem) {
            size_t cut = max_stem;
            while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
            out.resize(cut);
        }
        out += ext;
    }
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    if (out.empty()) return "upload_" + crypto::random_hex(4) + ".jpg";
    // 拦截 Windows 保留设备名（含带多点形式如 CON.art.jpg）。
    std::string first_seg = core::to_lower_ascii(out.substr(0, out.find('.')));
    while (!first_seg.empty() && first_seg.back() == ' ') first_seg.pop_back();
    const bool is_win_reserved =
        first_seg == "con" || first_seg == "prn" || first_seg == "aux" || first_seg == "nul" ||
        ((first_seg.size() == 4) &&
         (first_seg.starts_with("com") || first_seg.starts_with("lpt")) &&
         first_seg[3] >= '1' && first_seg[3] <= '9');
    return is_win_reserved ? ("_" + out) : out;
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

inline bool is_trusted_proxy_peer(const http::Request& req) {
    return req.proxy_trusted || http::is_loopback_ip_strict(req.remote_ip);
}

inline bool is_https_request(const http::Request& req) {
    if (!is_trusted_proxy_peer(req)) return false;
    std::string xfp = core::to_lower_ascii(req.header("x-forwarded-proto"));
    if (xfp == "https") return true;
    return req.header("cf-visitor").find("https") != std::string::npos;
}

inline std::string trusted_cf_country(const http::Request& req) {
    return is_trusted_proxy_peer(req) ? req.header("cf-ipcountry") : std::string{};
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
    resp.json(code, j.dump(-1, ' ', false, json::error_handler_t::replace));
    resp.set_header("Cache-Control", "no-store");
    resp.set_header("CDN-Cache-Control", "no-store");
    resp.set_header("Cloudflare-CDN-Cache-Control", "no-store");
}

inline void err_json(http::Response& resp, int code, const std::string& msg, bool need_login = false) {
    json j = {{"error", msg}};
    if (need_login) j["needLogin"] = true;
    resp.json(code, j.dump(-1, ' ', false, json::error_handler_t::replace));
    resp.set_header("Cache-Control", "no-store");
    resp.set_header("CDN-Cache-Control", "no-store");
    resp.set_header("Cloudflare-CDN-Cache-Control", "no-store");
}

inline bool reply_json(http::Response& resp, const json& j, int code = 200) {
    ok_json(resp, j, code);
    return true;
}

inline bool fail_json(http::Response& resp, int code, const std::string& msg, bool need_login = false) {
    err_json(resp, code, msg, need_login);
    return true;
}

inline bool is_direct_loopback(const http::Request& req) {
    return http::is_loopback_ip_strict(req.remote_ip) &&
           req.header("cf-ray").empty() &&
           req.header("forwarded").empty() &&
           req.header("x-forwarded-for").empty() &&
           req.header("cf-connecting-ip").empty();
}

inline std::string user_signing_key(const std::string& session_key) {
    return crypto::sha256_hex("user-session|" + session_key);
}

inline std::string effective_user_signing_key(const core::AdminAccount& admin) {
    return !admin.user_session_key.empty() ? admin.user_session_key : user_signing_key(admin.session_key);
}

inline std::string resolved_client_ip(const http::Request& req) {
    if (!is_trusted_proxy_peer(req)) return req.remote_ip;
    auto cf_ip = sakura::util::trim(req.header("cf-connecting-ip"));
    if (!cf_ip.empty() && http::is_valid_ip_literal(cf_ip)) return cf_ip;
    auto xff = req.header("x-forwarded-for");
    if (!xff.empty()) {
        // 取可信本机反代追加的最右一跳并校验 IP 语法，防止客户端伪造左侧 X-Forwarded-For。
        const auto last_comma = xff.rfind(',');
        auto rightmost = sakura::util::trim(
            last_comma == std::string::npos ? std::string_view(xff) : std::string_view(xff).substr(last_comma + 1));
        if (!rightmost.empty() && http::is_valid_ip_literal(rightmost)) return rightmost;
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

inline std::string string_field(const json& obj, const char* key) {
    const auto it = obj.find(key);
    return it != obj.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

// 约束：遵循 Rule of Five（禁用拷贝、移动时清空源路径），防止搬移或入容器时源析构提前删除暂存文件。
struct TemporaryFile {
    std::filesystem::path path;
    TemporaryFile() = default;
    explicit TemporaryFile(std::filesystem::path p) : path(std::move(p)) {}
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    TemporaryFile(TemporaryFile&& other) noexcept : path(std::move(other.path)) { other.path.clear(); }
    TemporaryFile& operator=(TemporaryFile&& other) noexcept {
        if (this != &other) {
            sakura::util::remove_quiet(path);
            path = std::move(other.path);
            other.path.clear();
        }
        return *this;
    }
    ~TemporaryFile() { sakura::util::remove_quiet(path); }
};

inline core::QueryParams parse_admin_filter(const core::json& filter) {
    core::QueryParams qp;
    qp.include_hidden = true;
    qp.unrestricted_rating = true;
    qp.bypass_folder_locks = true;
    if (!filter.is_object()) return qp;

    const auto read_string = [&](const char* key) -> std::string {
        return string_field(filter, key);
    };
    const auto read_tags = [&](const char* key) -> std::vector<std::string> {
        const auto value = filter.find(key);
        if (value == filter.end()) return {};
        if (value->is_string()) return core::split_tags(value->get<std::string>());
        if (!value->is_array()) return {};

        std::string raw;
        for (const auto& tag : *value) {
            if (!tag.is_string()) continue;
            raw += tag.get_ref<const std::string&>();
            raw += '\n';
        }
        return core::split_tags(raw);
    };

    qp.q = read_string("q");
    qp.folder = read_string("folder");
    qp.include_tags = read_tags("tag");
    qp.exclude_tags = read_tags("exclude");
    qp.only_untagged = filter.value("untagged", core::json(false)) == true;
    qp.no_source = filter.value("noSource", core::json(false)) == true;
    const auto visibility = read_string("visibility");
    if (visibility == "hidden" || visibility == "public") qp.visibility_filter = visibility;
    const auto rating_scope = read_string("ratingScope");
    if (rating_scope == "all_ages" || rating_scope == "R18" || rating_scope == "AI" || rating_scope == "Coser") {
        qp.rating_scope = rating_scope;
    }
    const auto orientation = read_string("orientation");
    if (orientation == "landscape" || orientation == "portrait" || orientation == "square") {
        qp.orientation = orientation;
    }
    const auto min_res = read_string("minRes");
    if (min_res == "2k" || min_res == "4k") qp.min_res = min_res;
    qp.tag_mode = read_string("tagMode") == "or" ? "or" : "and";
    return qp;
}

} // namespace sakura::api
