#pragma once

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace sakura::util {

inline std::string to_lower_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return s;
}

inline std::string to_upper_ascii(std::string s) {
    for (char& c : s) {
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    }
    return s;
}

inline std::string trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return std::string(s);
}

inline size_t utf8_codepoints(std::string_view s) {
    return std::count_if(s.begin(), s.end(), [](unsigned char c) { return (c & 0xC0) != 0x80; });
}

inline std::string url_encode(std::string_view s, bool keep_tilde = true) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' || (keep_tilde && c == '~')) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(hex[c >> 4]);
            out.push_back(hex[c & 0x0F]);
        }
    }
    return out;
}

inline bool is_loopback_ip(std::string_view ip) {
    return ip.starts_with("127.") || ip == "::1" || ip.starts_with("::ffff:127.");
}

inline int parse_int(std::string_view s, int def) {
    if (s.empty()) return def;
    int value;
    const auto end = s.data() + s.size();
    const auto result = std::from_chars(s.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? value : def;
}

inline uint64_t parse_u64(std::string_view s, uint64_t def) {
    if (s.empty()) return def;
    uint64_t value;
    const auto end = s.data() + s.size();
    const auto result = std::from_chars(s.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end ? value : def;
}

// 约束：Windows 走 MoveFileExW（写穿透替换）、POSIX 走同目录 rename；调用方须保证 tmp 与 dst 同目录同分区以维持原子替换语义。
inline bool replace_file_atomic(const std::filesystem::path& tmp, const std::filesystem::path& dst,
                                std::error_code& ec) {
#ifdef _WIN32
    if (MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        ec.clear();
    } else {
        ec.assign(static_cast<int>(GetLastError()), std::system_category());
    }
#else
    std::filesystem::rename(tmp, dst, ec);
#endif
    return !ec;
}

inline void remove_quiet(const std::filesystem::path& p) {
    if (p.empty()) return;
    std::error_code ec;
    std::filesystem::remove(p, ec);
}

inline std::atomic<uint64_t>& log_write_failure_counter() {
    static std::atomic<uint64_t> count{0};
    return count;
}

inline uint64_t log_write_failures() {
    return log_write_failure_counter().load(std::memory_order_relaxed);
}

inline void log_error(std::string_view tag, std::string_view message) {
    static std::mutex log_mtx;
    std::lock_guard<std::mutex> lock(log_mtx);
    std::cerr << '[' << tag << "] " << message << '\n';
    std::cerr.flush();
    if (!std::cerr.good()) {
        log_write_failure_counter().fetch_add(1, std::memory_order_relaxed);
        std::cerr.clear();
    }
}

} // namespace sakura::util
