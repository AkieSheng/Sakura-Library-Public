#pragma once

#include <filesystem>
#include <string>

namespace sakura {

// JSON、请求及响应都用 UTF-8，Windows 文件系统使用宽字符路径。
inline std::filesystem::path path_from_utf8(const std::string& text) {
    return std::filesystem::path(std::u8string(text.begin(), text.end()));
}

inline std::string utf8_path(const std::filesystem::path& path) {
    const auto bytes = path.generic_u8string();
    return {bytes.begin(), bytes.end()};
}

} // namespace sakura
