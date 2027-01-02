#include "crypto.hpp"
#include "paths.hpp"
#include "http_server.hpp"

#include <cstdio>
#include <fstream>
#include <charconv>
#include <chrono>
#include <nlohmann/json.hpp>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "util.hpp"

#include <algorithm>
#include <cctype>
#include <condition_variable>
#include <deque>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

namespace sakura::http {

static constexpr size_t kMaxBodyBytes = 64ULL * 1024 * 1024;
static constexpr size_t kMaxDefaultBodyBytes = 1024ULL * 1024;

static bool is_large_upload_route(std::string_view method, std::string_view path) {
    if (method != "POST") return false;
    return path == "/api/user/upload" ||
           path == "/api/user/direct-upload" ||
           path == "/api/admin/images/upload" ||
           path == "/api/admin/backgrounds";
}

bool is_valid_ip_literal(std::string_view ip) {
    if (ip.empty() || ip.size() >= INET6_ADDRSTRLEN || ip.find('\0') != std::string_view::npos) return false;
    const std::string s(ip);
    in_addr v4{};
    if (::inet_pton(AF_INET, s.c_str(), &v4) == 1) return true;
    in6_addr v6{};
    return ::inet_pton(AF_INET6, s.c_str(), &v6) == 1;
}

bool is_loopback_ip_strict(std::string_view ip) {
    if (ip.empty() || ip.size() >= INET6_ADDRSTRLEN || ip.find('\0') != std::string_view::npos) return false;
    const std::string s(ip);
    in_addr v4{};
    if (::inet_pton(AF_INET, s.c_str(), &v4) == 1) {
        return (ntohl(v4.s_addr) >> 24) == 127;
    }
    in6_addr v6{};
    if (::inet_pton(AF_INET6, s.c_str(), &v6) != 1) return false;
    bool is_v6_loop = true;
    for (int i = 0; i < 15; ++i) {
        if (v6.s6_addr[i] != 0) { is_v6_loop = false; break; }
    }
    if (is_v6_loop && v6.s6_addr[15] == 1) return true;
    bool is_v4_mapped = (v6.s6_addr[10] == 0xff && v6.s6_addr[11] == 0xff);
    for (int i = 0; i < 10 && is_v4_mapped; ++i) {
        if (v6.s6_addr[i] != 0) is_v4_mapped = false;
    }
    return is_v4_mapped && v6.s6_addr[12] == 127;
}

std::string normalize_ip_bucket(std::string_view ip) {
    if (ip.empty() || ip.size() >= INET6_ADDRSTRLEN || ip.find('\0') != std::string_view::npos) return std::string(ip);
    const std::string s(ip);
    in_addr v4{};
    if (::inet_pton(AF_INET, s.c_str(), &v4) == 1) return s;
    in6_addr v6{};
    if (::inet_pton(AF_INET6, s.c_str(), &v6) != 1) return s;
    bool is_v4_mapped = (v6.s6_addr[10] == 0xff && v6.s6_addr[11] == 0xff);
    for (int i = 0; i < 10 && is_v4_mapped; ++i) {
        if (v6.s6_addr[i] != 0) is_v4_mapped = false;
    }
    if (is_v4_mapped) {
        char buf[INET_ADDRSTRLEN]{};
        if (::inet_ntop(AF_INET, v6.s6_addr + 12, buf, sizeof(buf))) return buf;
    }
    // 使用二进制解析提取高 64 位输出规范 /64 桶，防止 :: 压缩写法拆散同一网段。
    char buf[48]{};
    const unsigned g0 = (static_cast<unsigned>(v6.s6_addr[0]) << 8) | v6.s6_addr[1];
    const unsigned g1 = (static_cast<unsigned>(v6.s6_addr[2]) << 8) | v6.s6_addr[3];
    const unsigned g2 = (static_cast<unsigned>(v6.s6_addr[4]) << 8) | v6.s6_addr[5];
    const unsigned g3 = (static_cast<unsigned>(v6.s6_addr[6]) << 8) | v6.s6_addr[7];
    std::snprintf(buf, sizeof(buf), "%x:%x:%x:%x::/64", g0, g1, g2, g3);
    return buf;
}

static bool is_valid_header_name(std::string_view name) {
    if (name.empty()) return false;
    return std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return c > 0x20 && c < 0x7F && c != ':';
    });
}

static std::string strip_header_crlf(std::string_view value) {
    std::string out;
    out.reserve(value.size());
    for (char c : value) {
        if (c != '\r' && c != '\n' && c != '\0') out.push_back(c);
    }
    return out;
}

static std::string find_disposition_param(std::string_view line, std::string_view key) {
    const std::string needle = std::string(key) + "=\"";
    size_t search = 0;
    while (search < line.size()) {
        size_t pos = line.find(needle, search);
        if (pos == std::string_view::npos) return {};
        if (pos == 0 || line[pos - 1] == ';' || std::isspace(static_cast<unsigned char>(line[pos - 1]))) {
            size_t start = pos + needle.size();
            size_t end = line.find('"', start);
            return end == std::string_view::npos ? std::string{} : std::string(line.substr(start, end - start));
        }
        search = pos + 1;
    }
    return {};
}

std::string url_decode(const std::string& s, bool plus_as_space) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '%' && i + 2 < s.size() &&
            std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
            std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                return 10 + (c - 'A');
            };
            out.push_back(static_cast<char>((hex(s[i + 1]) << 4) | hex(s[i + 2])));
            i += 2;
        } else if (plus_as_space && s[i] == '+') {
            out.push_back(' ');
        } else {
            out.push_back(s[i]);
        }
    }
    return out;
}

std::string status_reason(int code) {
    switch (code) {
        case 200: return "OK";
        case 201: return "Created";
        case 204: return "No Content";
        case 206: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 304: return "Not Modified";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        case 416: return "Range Not Satisfiable";
        case 429: return "Too Many Requests";
        case 451: return "Unavailable For Legal Reasons";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "OK";
    }
}

std::string Request::header(const std::string& lower_key) const {
    auto it = headers.find(lower_key);
    return it == headers.end() ? "" : it->second;
}

std::string Request::query_param(const std::string& key, const std::string& def) const {
    auto it = query.find(key);
    return it == query.end() ? def : it->second;
}

std::string Request::cookie(const std::string& name) const {
    auto it = cookies.find(name);
    return it == cookies.end() ? "" : it->second;
}

bool Request::parse_multipart(std::unordered_map<std::string, std::string>& fields,
                              std::vector<MultipartFile>& files) const {
    std::string ct = header("content-type");
    std::string low_ct = sakura::util::to_lower_ascii(ct);
    auto bpos = low_ct.find("boundary=");
    if (bpos == std::string::npos) return false;
    bpos += 9;
    auto bend = std::min(ct.find(';', bpos), ct.size());
    std::string boundary = sakura::util::trim(std::string_view(ct).substr(bpos, bend - bpos));
    if (boundary.size() >= 2 && boundary.front() == '"' && boundary.back() == '"') {
        boundary = boundary.substr(1, boundary.size() - 2);
    }
    if (boundary.empty()) return false;
    std::string delim = "--" + boundary;
    size_t pos = body.find(delim);
    if (pos == std::string::npos) return false;

    while (pos != std::string::npos) {
        pos += delim.size();
        if (pos + 2 <= body.size() && body.compare(pos, 2, "--") == 0) break;
        if (pos + 2 <= body.size() && body.compare(pos, 2, "\r\n") == 0) pos += 2;
        size_t next = body.find("\r\n" + delim, pos);
        if (next == std::string::npos) break;
        size_t hdr_end = body.find("\r\n\r\n", pos);
        if (hdr_end == std::string::npos || hdr_end + 4 > next) {
            pos = next + 2;
            continue;
        }
        std::string hdrs = body.substr(pos, hdr_end - pos);
        std::string content = body.substr(hdr_end + 4, next - (hdr_end + 4));

        std::string name, filename, part_ct;
        std::istringstream iss(hdrs);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            std::string low = sakura::util::to_lower_ascii(line);
            if (low.rfind("content-disposition:", 0) == 0) {
                const auto parsed_name = find_disposition_param(line, "name");
                if (!parsed_name.empty()) name = parsed_name;
                const auto parsed_file = find_disposition_param(line, "filename");
                if (!parsed_file.empty()) filename = parsed_file;
            } else if (low.rfind("content-type:", 0) == 0) {
                part_ct = sakura::util::trim(std::string_view(line).substr(13));
            }
        }
        if (!filename.empty()) {
            files.push_back(MultipartFile{name, filename, part_ct, std::move(content)});
        } else if (!name.empty()) {
            fields[name] = std::move(content);
        }
        pos = next + 2;
    }
    return true;
}

void Response::set_header(const std::string& k, const std::string& v) {
    if (!is_valid_header_name(k)) return;
    std::string clean_v = strip_header_crlf(v);
    std::string lk = sakura::util::to_lower_ascii(k);
    for (auto& kv : headers) {
        if (sakura::util::to_lower_ascii(kv.first) == lk) {
            kv.second = std::move(clean_v);
            return;
        }
    }
    headers.emplace_back(k, std::move(clean_v));
}

void Response::add_header(const std::string& k, const std::string& v) {
    if (!is_valid_header_name(k)) return;
    headers.emplace_back(k, strip_header_crlf(v));
}

void Response::json(int code, const std::string& json_str) {
    status = code;
    content_type = "application/json; charset=utf-8";
    body = json_str;
    file_path.clear();
}

void Response::text(int code, const std::string& txt, const std::string& ct) {
    status = code;
    content_type = ct;
    body = txt;
    file_path.clear();
}

static void close_socket(std::intptr_t fd) {
#ifdef _WIN32
    ::closesocket(fd);
#else
    ::close(fd);
#endif
}

static bool send_all(std::intptr_t fd, const char* buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        auto n = ::send(fd, buf + sent, len - sent, 0);
        if (n < 0) {
#ifndef _WIN32
            if (errno == EINTR) continue;
#endif
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

static long recv_some(std::intptr_t fd, char* buf, size_t cap) {
    while (true) {
        auto n = ::recv(fd, buf, cap, 0);
#ifndef _WIN32
        if (n < 0 && errno == EINTR) continue;
#endif
        return static_cast<long>(n);
    }
}

// 仅返回固定静态中文地区文案，避免将未受信任的请求头原文拼入 HTML。
static const char* blocked_country_label(const std::string& cc_raw) {
    if (cc_raw.empty()) return nullptr;
    const auto cc = sakura::util::to_upper_ascii(cc_raw);
    if (cc == "CN") return "中国大陆（CN）";
    if (cc == "HK") return "中国香港（HK）";
    if (cc == "MO") return "中国澳门（MO）";
    if (cc == "TW") return "中国台湾（TW）";
    if (cc == "KP") return "朝鲜（KP）";
    if (cc == "MN") return "蒙古（MN）";
    return nullptr;
}

static std::string build_geo_blocked_html(const char* region_label) {
    std::string html;
    html.reserve(1024);
    html +=
        "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<meta name=\"robots\" content=\"noindex,nofollow\">"
        "<title>不受支持的地区</title>"
        "<style>html,body{margin:0;height:100%;background:#fff;display:grid;place-items:center;"
        "font-family:-apple-system,BlinkMacSystemFont,'PingFang SC','Microsoft YaHei','Segoe UI',Roboto,sans-serif;"
        "user-select:none}"
        ".box{display:flex;flex-direction:column;align-items:center;gap:14px;padding:24px;text-align:center}"
        ".region{margin:4px 0 0;color:#555;font-size:15px;font-weight:500}"
        ".msg{margin:0;color:#111;font-size:20px;font-weight:600;letter-spacing:.02em}</style></head>"
        "<body><div class=\"box\">"
        "<svg width=\"76\" height=\"76\" viewBox=\"0 0 72 72\" fill=\"none\" aria-hidden=\"true\">"
        "<circle cx=\"36\" cy=\"36\" r=\"33\" stroke=\"#d92d20\" stroke-width=\"5\"/>"
        "<path d=\"M24 24L48 48M48 24L24 48\" stroke=\"#d92d20\" stroke-width=\"5.5\" stroke-linecap=\"round\"/>"
        "</svg><p class=\"region\">当前所在地区：";
    html += region_label;
    html += "</p><p class=\"msg\">不受支持的地区</p></div></body></html>";
    return html;
}

struct Server::ConnState {
    std::intptr_t fd = -1;
    std::string remote_ip;
    std::string buf;
    int req_count = 0;
    std::chrono::steady_clock::time_point idle_since{};
};

static constexpr size_t kMaxIdleConns = 512;
static constexpr int kKeepAliveIdleSec = 15;
static constexpr int kMaxRequestsPerConn = 64;

Server::Server(std::string host, int port, size_t threads)
    : host_(std::move(host)),
      port_(port),
      threads_(threads ? threads : std::max<size_t>(16, std::thread::hardware_concurrency() * 4)) {}

Server::~Server() { stop(); }

void Server::wake_poller() {
#ifndef _WIN32
    int wfd = wake_write_fd_.load(std::memory_order_acquire);
    if (wfd >= 0) {
        char b = 'w';
        ssize_t ignored = ::write(wfd, &b, 1);
        (void)ignored;
    }
#endif
}

void Server::stop() {
    running_.store(false);
    auto fd = listen_fd_.exchange(-1);
    if (fd >= 0) {
#ifdef _WIN32
        ::shutdown(fd, SD_BOTH);
#else
        ::shutdown(fd, SHUT_RDWR);
#endif
        close_socket(fd);
    }
    wake_poller();
}

bool Server::start() {
#ifdef _WIN32
    WSADATA data;
    if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return false;
    struct WinsockCleanup {
        ~WinsockCleanup() { WSACleanup(); }
    } winsock_cleanup;
#endif
    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) return false;
    int opt = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&opt), sizeof(opt));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port_));
    if (host_ == "0.0.0.0" || host_.empty()) {
        addr.sin_addr.s_addr = INADDR_ANY;
    } else if (::inet_pton(AF_INET, host_.c_str(), &addr.sin_addr) != 1) {
        close_socket(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close_socket(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    if (::listen(listen_fd_, 512) < 0) {
        close_socket(listen_fd_);
        listen_fd_ = -1;
        return false;
    }

#ifndef _WIN32
    int pipe_fds[2] = {-1, -1};
    if (::pipe(pipe_fds) != 0) {
        close_socket(listen_fd_);
        listen_fd_ = -1;
        return false;
    }
    for (int pfd : pipe_fds) {
        int fl = ::fcntl(pfd, F_GETFL, 0);
        if (fl >= 0) ::fcntl(pfd, F_SETFL, fl | O_NONBLOCK);
        int fdfl = ::fcntl(pfd, F_GETFD, 0);
        if (fdfl >= 0) ::fcntl(pfd, F_SETFD, fdfl | FD_CLOEXEC);
    }
    wake_write_fd_.store(pipe_fds[1], std::memory_order_release);
#endif

    running_.store(true);
    std::mutex q_mtx;
    std::condition_variable q_cv;
    std::deque<ConnState> work_queue;

    std::mutex idle_mtx;
    std::vector<ConnState> idle_inbox;

    auto enqueue_work = [&](ConnState&& conn) {
        {
            std::lock_guard<std::mutex> lk(q_mtx);
            if (work_queue.size() > 2048) {
                close_socket(conn.fd);
                conn.fd = -1;
                return;
            }
            work_queue.push_back(std::move(conn));
        }
        q_cv.notify_one();
    };

    auto enqueue_idle = [&](ConnState&& conn) {
        {
            std::lock_guard<std::mutex> lk(idle_mtx);
            idle_inbox.push_back(std::move(conn));
        }
        wake_poller();
    };

    // 用单线程 poll/WSAPoll 托管所有空闲 Keep-Alive 连接，彻底避免空闲长连接占满工作线程池。
    std::thread poller([&]() {
        std::vector<ConnState> idle;
        idle.reserve(128);
#ifdef _WIN32
        std::vector<WSAPOLLFD> pfds;
#else
        std::vector<pollfd> pfds;
#endif
        while (running_.load()) {
            {
                std::lock_guard<std::mutex> lk(idle_mtx);
                for (auto& c : idle_inbox) idle.push_back(std::move(c));
                idle_inbox.clear();
            }
            if (idle.size() > kMaxIdleConns) {
                size_t drop = idle.size() - kMaxIdleConns;
                for (size_t i = 0; i < drop; ++i) close_socket(idle[i].fd);
                idle.erase(idle.begin(), idle.begin() + static_cast<std::ptrdiff_t>(drop));
            }
            pfds.clear();
#ifndef _WIN32
            pfds.push_back(pollfd{pipe_fds[0], POLLIN, 0});
#endif
            for (const auto& c : idle) {
#ifdef _WIN32
                pfds.push_back(WSAPOLLFD{static_cast<SOCKET>(c.fd), POLLRDNORM, 0});
#else
                pfds.push_back(pollfd{static_cast<int>(c.fd), POLLIN, 0});
#endif
            }
#ifdef _WIN32
            if (pfds.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
                continue;
            }
            int ready = ::WSAPoll(pfds.data(), static_cast<ULONG>(pfds.size()), 50);
#else
            int ready = ::poll(pfds.data(), pfds.size(), 500);
#endif
            if (!running_.load()) break;
            if (ready < 0) continue;
#ifndef _WIN32
            if (pfds[0].revents & POLLIN) {
                char drain[64];
                while (::read(pipe_fds[0], drain, sizeof(drain)) > 0) {}
            }
            const size_t base = 1;
#else
            const size_t base = 0;
#endif
            const auto now = std::chrono::steady_clock::now();
            std::vector<ConnState> keep;
            keep.reserve(idle.size());
            for (size_t i = 0; i < idle.size(); ++i) {
                auto& c = idle[i];
                short rev = pfds[base + i].revents;
                if (rev & (POLLERR | POLLNVAL)) {
                    close_socket(c.fd);
                    continue;
                }
                if (rev & (POLLIN | POLLHUP)) {
#ifndef _WIN32
                    char peek = 0;
                    ssize_t pr = ::recv(c.fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                    if (pr > 0) {
                        enqueue_work(std::move(c));
                    } else if (pr == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                        close_socket(c.fd);
                    } else {
                        keep.push_back(std::move(c));
                    }
#else
                    enqueue_work(std::move(c));
#endif
                    continue;
                }
                if (std::chrono::duration_cast<std::chrono::seconds>(now - c.idle_since).count() >= kKeepAliveIdleSec) {
                    close_socket(c.fd);
                    continue;
                }
                keep.push_back(std::move(c));
            }
            idle.swap(keep);
        }
        for (auto& c : idle) close_socket(c.fd);
        std::lock_guard<std::mutex> lk(idle_mtx);
        for (auto& c : idle_inbox) close_socket(c.fd);
        idle_inbox.clear();
    });

    std::vector<std::thread> workers;
    workers.reserve(threads_);
    for (size_t i = 0; i < threads_; ++i) {
        workers.emplace_back([&]() {
            while (true) {
                ConnState conn;
                {
                    std::unique_lock<std::mutex> lk(q_mtx);
                    q_cv.wait(lk, [&]() { return !running_.load() || !work_queue.empty(); });
                    if (!running_.load() && work_queue.empty()) return;
                    conn = std::move(work_queue.front());
                    work_queue.pop_front();
                }
                while (running_.load() && conn.req_count < kMaxRequestsPerConn) {
                    bool keep_alive = handle_one_request(conn);
                    ++conn.req_count;
                    if (!keep_alive || conn.req_count >= kMaxRequestsPerConn || !running_.load()) {
                        close_socket(conn.fd);
                        conn.fd = -1;
                        break;
                    }
                    if (!conn.buf.empty()) continue;
                    conn.idle_since = std::chrono::steady_clock::now();
                    enqueue_idle(std::move(conn));
                    conn.fd = -1;
                    break;
                }
                if (conn.fd >= 0) close_socket(conn.fd);
            }
        });
    }

    std::int64_t last_accept_err_log_ms = 0;
    while (running_.load()) {
        sockaddr_in cli{};
        socklen_t clilen = sizeof(cli);
        std::intptr_t cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clilen);
        if (cfd < 0) {
            if (!running_.load()) break;
#ifdef _WIN32
            const int err = WSAGetLastError();
            const bool fd_exhausted = (err == WSAEMFILE || err == WSAENOBUFS);
#else
            const int err = errno;
            const bool fd_exhausted = (err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM);
#endif
            if (fd_exhausted) {
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                if (now_ms - last_accept_err_log_ms >= 5000) {
                    last_accept_err_log_ms = now_ms;
                    sakura::util::log_error("accept", "socket descriptor exhausted, backing off 50ms");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            continue;
        }
        int one = 1;
        ::setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
#ifdef _WIN32
        DWORD tv = 15000;
#else
        timeval tv{};
        tv.tv_sec = 15;
#endif
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));

        char ipbuf[INET_ADDRSTRLEN]{};
        ::inet_ntop(AF_INET, &cli.sin_addr, ipbuf, sizeof(ipbuf));
        ConnState conn;
        conn.fd = cfd;
        conn.remote_ip = ipbuf;
        conn.idle_since = std::chrono::steady_clock::now();
        enqueue_idle(std::move(conn));
    }

    running_.store(false);
    wake_poller();
    if (poller.joinable()) poller.join();
    q_cv.notify_all();
    for (auto& t : workers) {
        if (t.joinable()) t.join();
    }
    for (auto& c : work_queue) close_socket(c.fd);
    for (auto& c : idle_inbox) close_socket(c.fd);
#ifndef _WIN32
    wake_write_fd_.exchange(-1);
    ::close(pipe_fds[0]);
    ::close(pipe_fds[1]);
#endif
    return true;
}

bool Server::handle_one_request(ConnState& conn) {
    const std::intptr_t fd = conn.fd;
    std::string& buf = conn.buf;
    if (buf.capacity() < 8192) buf.reserve(8192);
    char chunk[8192];
    const auto hdr_start = std::chrono::steady_clock::now();

    size_t hdr_end = buf.find("\r\n\r\n");
    while (hdr_end == std::string::npos) {
        auto n = recv_some(fd, chunk, sizeof(chunk));
        if (n <= 0) return false;
        buf.append(chunk, static_cast<size_t>(n));
        if (buf.size() > 65536 || std::chrono::steady_clock::now() - hdr_start > std::chrono::seconds(15)) return false;
        hdr_end = buf.find("\r\n\r\n");
    }

    std::string head = buf.substr(0, hdr_end);
    buf.erase(0, hdr_end + 4);

    auto send_bad_request = [&]() {
        const char msg[] =
            "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nContent-Length: 11\r\nConnection: close\r\n\r\nBad Request";
        send_all(fd, msg, sizeof(msg) - 1);
    };

    // 严格按 CRLF 切分请求行与请求头，拒绝裸 LF/CR 防止代理与源站分歧引发请求走私。
    std::vector<std::string_view> head_lines;
    size_t line_pos = 0;
    while (line_pos <= head.size()) {
        size_t crlf = head.find("\r\n", line_pos);
        std::string_view part = crlf == std::string::npos
            ? std::string_view(head).substr(line_pos)
            : std::string_view(head).substr(line_pos, crlf - line_pos);
        if (part.find('\r') != std::string_view::npos || part.find('\n') != std::string_view::npos) {
            send_bad_request();
            return false;
        }
        head_lines.push_back(part);
        if (crlf == std::string::npos) break;
        line_pos = crlf + 2;
    }
    if (head_lines.empty()) {
        send_bad_request();
        return false;
    }

    Request req;
    req.remote_ip = conn.remote_ip;

    const std::string_view req_line = head_lines.front();
    const size_t sp1 = req_line.find(' ');
    const size_t sp2 = sp1 == std::string_view::npos ? std::string_view::npos : req_line.find(' ', sp1 + 1);
    if (sp1 == std::string_view::npos || sp2 == std::string_view::npos ||
        req_line.find(' ', sp2 + 1) != std::string_view::npos) {
        send_bad_request();
        return false;
    }
    req.method = std::string(req_line.substr(0, sp1));
    req.raw_target = std::string(req_line.substr(sp1 + 1, sp2 - sp1 - 1));
    const std::string ver(req_line.substr(sp2 + 1));
    if (req.method.empty() || req.raw_target.empty() || req.raw_target.size() > 4096 ||
        (ver != "HTTP/1.1" && ver != "HTTP/1.0")) {
        send_bad_request();
        return false;
    }

    auto qpos = req.raw_target.find('?');
    if (qpos == std::string::npos) {
        req.path = url_decode(req.raw_target, false);
    } else {
        req.path = url_decode(req.raw_target.substr(0, qpos), false);
        req.query_string = req.raw_target.substr(qpos + 1);
        std::istringstream qss(req.query_string);
        std::string kv;
        while (std::getline(qss, kv, '&')) {
            if (kv.empty()) continue;
            auto eq = kv.find('=');
            if (eq == std::string::npos) req.query[url_decode(kv)] = "";
            else req.query[url_decode(kv.substr(0, eq))] = url_decode(kv.substr(eq + 1));
        }
    }

    // 拦截畸形控制字符与空字节注入，防止请求走私与路径截断攻击
    for (unsigned char ch : req.path) {
        if (ch < 0x20 || ch == 0x7F) {
            send_bad_request();
            return false;
        }
    }

    int header_count = 0;
    bool seen_content_length = false;
    bool seen_host = false;
    bool seen_origin = false;
    bool seen_auth = false;
    bool seen_site_unlock = false;
    bool seen_vault = false;
    bool seen_client = false;
    for (size_t i = 1; i < head_lines.size(); ++i) {
        const std::string_view header = head_lines[i];
        if (header.size() > 8192 || ++header_count > 100) {
            send_bad_request();
            return false;
        }
        auto col = header.find(':');
        if (col == std::string_view::npos) {
            send_bad_request();
            return false;
        }
        const std::string_view raw_key = header.substr(0, col);
        if (!is_valid_header_name(raw_key)) {
            send_bad_request();
            return false;
        }
        std::string hkey = sakura::util::to_lower_ascii(std::string(raw_key));
        std::string hval = sakura::util::trim(header.substr(col + 1));
        if (hval.find('\0') != std::string::npos) {
            send_bad_request();
            return false;
        }
        if (hkey == "transfer-encoding") {
            send_bad_request();
            return false;
        }
        if (hkey == "content-length") {
            if (seen_content_length) {
                send_bad_request();
                return false;
            }
            seen_content_length = true;
        } else if (hkey == "host") {
            if (seen_host) {
                send_bad_request();
                return false;
            }
            seen_host = true;
        } else if (hkey == "authorization") {
            if (seen_auth) {
                send_bad_request();
                return false;
            }
            seen_auth = true;
        } else if (hkey == "x-sakura-site-unlock") {
            if (seen_site_unlock) {
                send_bad_request();
                return false;
            }
            seen_site_unlock = true;
        } else if (hkey == "x-sakura-vault") {
            if (seen_vault) {
                send_bad_request();
                return false;
            }
            seen_vault = true;
        } else if (hkey == "x-sakura-client") {
            if (seen_client) {
                send_bad_request();
                return false;
            }
            seen_client = true;
        } else if (hkey == "origin") {
            if (seen_origin) {
                send_bad_request();
                return false;
            }
            seen_origin = true;
        }
        if (hkey == "cookie") {
            auto existing = req.headers.find("cookie");
            if (existing != req.headers.end() && !existing->second.empty()) {
                if (!hval.empty()) existing->second += "; " + hval;
                continue;
            }
        }
        req.headers[std::move(hkey)] = std::move(hval);
    }

    std::string ckhdr = req.header("cookie");
    if (!ckhdr.empty()) {
        std::istringstream css(ckhdr);
        std::string kv;
        while (std::getline(css, kv, ';')) {
            auto eq = kv.find('=');
            if (eq == std::string::npos) continue;
            const std::string_view cookie(kv);
            req.cookies[sakura::util::trim(cookie.substr(0, eq))] =
                url_decode(sakura::util::trim(cookie.substr(eq + 1)), false);
        }
    }
    size_t content_len = 0;
    std::string cl = req.header("content-length");
    if (!cl.empty()) {
        if (!std::all_of(cl.begin(), cl.end(), [](unsigned char c) { return std::isdigit(c) != 0; })) {
            send_bad_request();
            return false;
        }
        auto parsed = std::from_chars(cl.data(), cl.data() + cl.size(), content_len);
        if (parsed.ec != std::errc{} || parsed.ptr != cl.data() + cl.size()) {
            send_bad_request();
            return false;
        }
    }
    const bool peer_is_loopback = is_loopback_ip_strict(conn.remote_ip);
    const bool origin_secret_ok = origin_secret_.empty() ||
        crypto::constant_time_eq(req.header("x-sakura-origin-secret"), origin_secret_);
    const bool proxy_trusted = peer_is_loopback || (!origin_secret_.empty() && origin_secret_ok);
    req.proxy_trusted = proxy_trusted;
    const bool is_mail_webhook = req.method == "POST" && req.path == "/api/internal/email-verify-webhook";
    const char* blocked_region = (geo_block_ && proxy_trusted && !is_mail_webhook)
        ? blocked_country_label(req.header("cf-ipcountry"))
        : nullptr;
    const bool cf_gate_blocked = require_cf_ && !peer_is_loopback &&
        (!origin_secret_.empty() ? !origin_secret_ok : req.header("cf-ray").empty());
    const bool is_head = req.method == "HEAD";
    auto send_early = [&](int code, const std::string& content_type, const std::string& body,
                          const std::string& extra_headers = "") {
        std::string hdr = "HTTP/1.1 " + std::to_string(code) + " " + status_reason(code)
                        + "\r\nContent-Type: " + content_type
                        + "\r\nContent-Length: " + std::to_string(body.size())
                        + "\r\nCache-Control: no-store, no-cache, must-revalidate"
                        + "\r\nCDN-Cache-Control: no-store\r\nCloudflare-CDN-Cache-Control: no-store"
                        + "\r\nX-Content-Type-Options: nosniff\r\nX-Frame-Options: DENY"
                        + "\r\nReferrer-Policy: strict-origin-when-cross-origin"
                        + "\r\nPermissions-Policy: camera=(), microphone=(), geolocation=(), payment=(), usb=()"
                        + "\r\nCross-Origin-Opener-Policy: same-origin\r\nCross-Origin-Resource-Policy: same-origin"
                        + extra_headers
                        + "\r\nConnection: close\r\n\r\n";
        if (!is_head) hdr += body;
        send_all(fd, hdr.data(), hdr.size());
    };
    // 在读取大请求体之前前置执行地域/源站门禁与方法/路由体积校验，避免鉴权前 Slow-POST 占满线程池。
    if (blocked_region) {
        std::string body, ct, extra = "\r\nVary: CF-IPCountry\r\nX-Robots-Tag: noindex, nofollow";
        if (req.path.rfind("/api/", 0) == 0) {
            body = nlohmann::json{
                {"error", std::string("当前所在地区（") + blocked_region + "）不受支持，无法访问本站点"},
                {"geoBlocked", true},
                {"region", blocked_region},
            }.dump();
            ct = "application/json; charset=utf-8";
        } else {
            body = build_geo_blocked_html(blocked_region);
            ct = "text/html; charset=utf-8";
            extra += "\r\nContent-Security-Policy: default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
                     "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; "
                     "frame-ancestors 'none'; object-src 'none'; base-uri 'self'; form-action 'self'";
        }
        send_early(451, ct, body, extra);
        return false;
    }
    if (cf_gate_blocked) {
        send_early(403, "text/plain; charset=utf-8",
                   "Direct origin access is forbidden. Please access via Cloudflare.");
        return false;
    }
    if ((req.method == "GET" || req.method == "HEAD" || req.method == "DELETE") && content_len > 0) {
        send_bad_request();
        return false;
    }
    const size_t body_limit = is_large_upload_route(req.method, req.path) ? kMaxBodyBytes : kMaxDefaultBodyBytes;
    if (content_len > body_limit) {
        send_early(413, "application/json; charset=utf-8", "{\"error\":\"请求体过大\"}");
        return false;
    }
    const auto body_start = std::chrono::steady_clock::now();
    while (buf.size() < content_len) {
        auto n = recv_some(fd, chunk, sizeof(chunk));
        if (n <= 0 || std::chrono::steady_clock::now() - body_start > std::chrono::seconds(120)) return false;
        buf.append(chunk, static_cast<size_t>(n));
    }
    if (content_len > 0) {
        // 无管线尾字节时直接 swap 避免 128 MiB 峰值拷贝；存在尾字节且原容量过大时拷尾字节释放大缓冲区。
        if (buf.size() == content_len) {
            req.body.swap(buf);
            buf.clear();
        } else {
            req.body.assign(buf.data(), content_len);
            if (buf.capacity() > 65536) {
                std::string tail(buf.data() + content_len, buf.size() - content_len);
                buf.swap(tail);
            } else {
                buf.erase(0, content_len);
            }
        }
    }

    const auto conn_hdr = sakura::util::to_lower_ascii(req.header("connection"));
    bool keep_alive = ((ver == "HTTP/1.0" && conn_hdr == "keep-alive") ||
                       (ver == "HTTP/1.1" && conn_hdr != "close")) &&
                      (conn.req_count + 1 < kMaxRequestsPerConn);
    Response resp;

    if (handler_) {
        try {
            handler_(req, resp);
        } catch (const nlohmann::json::exception&) {
            resp = {};
            resp.json(400, R"({"error":"请求字段格式错误"})");
            resp.set_header("Cache-Control", "no-store");
        } catch (const std::exception& e) {
            sakura::util::log_error("http", e.what());
            resp = {};
            resp.json(500, R"({"error":"服务端处理失败"})");
            resp.set_header("Cache-Control", "no-store");
        }
    } else {
        resp.text(404, "Not Found");
    }

    std::uintmax_t file_size = 0, offset = 0;
    if (!resp.file_path.empty()) {
        std::error_code error;
        const auto path = path_from_utf8(resp.file_path);
        file_size = std::filesystem::file_size(path, error);
        if (error) resp.text(404, "Not Found");
        else {
            const auto modified = std::filesystem::last_write_time(path, error);
            if (!error) {
                const auto stamp = std::chrono::system_clock::to_time_t(std::chrono::file_clock::to_sys(modified));
                std::tm utc{};
#ifdef _WIN32
                gmtime_s(&utc, &stamp);
#else
                gmtime_r(&stamp, &utc);
#endif
                std::ostringstream date;
                date.imbue(std::locale::classic());
                date << std::put_time(&utc, "%a, %d %b %Y %H:%M:%S GMT");
                resp.set_header("Last-Modified", date.str());
                if (req.header("if-modified-since") == date.str()) resp.status = 304;
            }
            resp.set_header("Accept-Ranges", "bytes");
            auto range = req.header("range");
            if (resp.status == 200 && !is_head && range.starts_with("bytes=") &&
                range.find(',') == std::string::npos && req.header("if-range").empty()) {
                const auto total = std::to_string(file_size);
                if (file_size == 0) {
                    resp.set_header("Content-Range", "bytes */0");
                    resp.text(416, "Range Not Satisfiable");
                } else {
                    auto dash = range.find('-', 6);
                    auto number = [](std::string_view value, std::uintmax_t& n) {
                        const auto end = value.data() + value.size();
                        auto result = std::from_chars(value.data(), end, n);
                        return result.ec == std::errc{} && result.ptr == end;
                    };
                    std::uintmax_t last = file_size - 1;
                    bool valid = false;
                    if (dash == 6) {
                        std::uintmax_t suffix;
                        valid = number(range.substr(7), suffix) && suffix > 0;
                        if (valid) offset = file_size - std::min(file_size, suffix);
                    } else if (dash != std::string::npos) {
                        valid = number(range.substr(6, dash - 6), offset) &&
                                (dash + 1 == range.size() || number(range.substr(dash + 1), last));
                    }
                    if (!valid || offset >= file_size || offset > last) {
                        resp.set_header("Content-Range", "bytes */" + total);
                        resp.text(416, "Range Not Satisfiable");
                    } else {
                        last = std::min(last, file_size - 1);
                        resp.status = 206;
                        resp.set_header("Content-Range", "bytes " + std::to_string(offset) + "-" +
                                        std::to_string(last) + "/" + total);
                        file_size = last - offset + 1;
                    }
                }
            }
        }
    }
    if (resp.status >= 400) resp.set_header("Cache-Control", "no-store");
    if (std::any_of(resp.headers.begin(), resp.headers.end(), [](const auto& h) {
            return sakura::util::to_lower_ascii(h.first) == "cache-control" &&
                   h.second.find("no-store") != std::string::npos;
        })) {
        resp.set_header("CDN-Cache-Control", "no-store");
        resp.set_header("Cloudflare-CDN-Cache-Control", "no-store");
    }

    // 全站纵深安全响应头：阻断 MIME 嗅探、点击劫持、跨站嵌入、XSS 与外域脚本注入
    resp.set_header("X-Content-Type-Options", "nosniff");
    resp.set_header("X-Frame-Options", "DENY");
    resp.set_header("Referrer-Policy", "strict-origin-when-cross-origin");
    resp.set_header("Permissions-Policy", "camera=(), microphone=(), geolocation=(), payment=(), usb=()");
    resp.set_header("Cross-Origin-Opener-Policy", "same-origin");
    resp.set_header("Cross-Origin-Resource-Policy", "same-origin");
    if (proxy_trusted &&
        (sakura::util::to_lower_ascii(req.header("x-forwarded-proto")) == "https" ||
         req.header("cf-visitor").find("https") != std::string::npos)) {
        resp.set_header("Strict-Transport-Security", "max-age=31536000; includeSubDomains");
    }
    if (resp.content_type.find("text/html") != std::string::npos) {
        resp.set_header("Content-Security-Policy",
                        "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
                        "img-src 'self' data: blob:; font-src 'self' data:; connect-src 'self'; "
                        "frame-ancestors 'none'; object-src 'none'; base-uri 'self'; form-action 'self'");
    }
    auto append_headers = [&](std::string& out, std::uintmax_t content_length) {
        out.append("HTTP/1.1 ").append(std::to_string(resp.status)).append(" ")
            .append(status_reason(resp.status)).append("\r\n");
        out.append("Content-Type: ").append(strip_header_crlf(resp.content_type)).append("\r\n");
        out.append("Content-Length: ").append(std::to_string(content_length)).append("\r\n");
        out.append("Connection: ").append(keep_alive ? "keep-alive" : "close").append("\r\n");
        for (const auto& [name, value] : resp.headers) {
            if (!is_valid_header_name(name)) continue;
            out.append(name).append(": ").append(strip_header_crlf(value)).append("\r\n");
        }
        out.append("\r\n");
    };

    if (!resp.file_path.empty()) {
        std::string hs;
        append_headers(hs, file_size);
        if (!send_all(fd, hs.data(), hs.size())) return false;
        if (!is_head && resp.status != 304 && file_size > 0) {
#ifdef _WIN32
            std::ifstream file(path_from_utf8(resp.file_path), std::ios::binary);
            file.seekg(offset);
            char block[65536];
            auto remaining = file_size;
            while (remaining > 0) {
                auto count = std::min<std::size_t>(remaining, sizeof(block));
                if (!file.read(block, count) || !send_all(fd, block, count)) return false;
                remaining -= count;
            }
#else
            int ffd = ::open(resp.file_path.c_str(), O_RDONLY | O_CLOEXEC);
            if (ffd < 0) return false;
            off_t off = static_cast<off_t>(offset);
            ssize_t rem = file_size;
            while (rem > 0) {
                ssize_t n = ::sendfile(fd, ffd, &off, static_cast<size_t>(std::min<ssize_t>(rem, 1 << 20)));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { ::close(ffd); return false; }
                rem -= n;
            }
            ::close(ffd);
#endif
        }
        return keep_alive;
    }

    std::string message;
    const size_t body_len = (is_head && resp.head_content_length >= 0)
        ? static_cast<size_t>(resp.head_content_length)
        : resp.body.size();
    append_headers(message, body_len);
    if (!is_head) message.append(resp.body);
    if (!send_all(fd, message.data(), message.size())) return false;
    return keep_alive;
}

} // namespace sakura::http
