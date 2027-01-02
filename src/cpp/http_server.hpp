#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace sakura::http {

struct MultipartFile {
    std::string field_name;
    std::string filename;
    std::string content_type;
    std::string data;
};

struct Request {
    std::string method;
    std::string raw_target;
    std::string path;
    std::string query_string;
    std::string remote_ip;
    bool proxy_trusted = false;
    std::unordered_map<std::string, std::string> headers; // lowercase keys
    std::unordered_map<std::string, std::string> query;
    std::unordered_map<std::string, std::string> cookies;
    std::string body;

    std::string header(const std::string& lower_key) const;
    std::string query_param(const std::string& key, const std::string& def = "") const;
    std::string cookie(const std::string& name) const;
    bool parse_multipart(std::unordered_map<std::string, std::string>& fields,
                         std::vector<MultipartFile>& files) const;
};

struct Response {
    int status = 200;
    std::string content_type = "application/json; charset=utf-8";
    std::vector<std::pair<std::string, std::string>> headers;
    std::string body;
    std::string file_path; // 非空时直接零拷贝/分块流式发送文件
    int64_t head_content_length = -1; // HEAD 响应显式长度（>=0 时免读全量 body）

    void set_header(const std::string& k, const std::string& v);
    void add_header(const std::string& k, const std::string& v);
    void json(int code, const std::string& json_str);
    void text(int code, const std::string& txt, const std::string& ct = "text/plain; charset=utf-8");
};

using Handler = std::function<void(const Request&, Response&)>;

class Server {
public:
    Server(std::string host, int port, size_t threads = 0);
    ~Server();

    void set_handler(Handler h) { handler_ = std::move(h); }
    void set_geo_block_cn_hk_mo_tw(bool enabled) { geo_block_ = enabled; }
    void set_require_cloudflare(bool enabled) { require_cf_ = enabled; }
    void set_origin_secret(std::string secret) { origin_secret_ = std::move(secret); }

    bool start();
    void stop();

private:
    struct ConnState;
    bool handle_one_request(ConnState& conn);
    void wake_poller();

    std::string host_;
    int port_;
    size_t threads_;
    std::atomic<std::intptr_t> listen_fd_ = -1;
    std::atomic<int> wake_write_fd_{-1};
    std::atomic<bool> running_{false};
    bool geo_block_ = true;
    bool require_cf_ = false;
    std::string origin_secret_;
    Handler handler_;
};

bool is_valid_ip_literal(std::string_view ip);
bool is_loopback_ip_strict(std::string_view ip);
std::string normalize_ip_bucket(std::string_view ip);

std::string url_decode(const std::string& s, bool plus_as_space = true);
std::string status_reason(int code);

} // namespace sakura::http
