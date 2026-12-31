#pragma once

#include "http_server.hpp"
#include "store.hpp"

namespace sakura::api {

bool admin_routes(core::Store& store, const http::Request& req, http::Response& resp);
std::optional<std::string> normalize_target_folder(std::string folder);

// 调用方持有 store.mutex() 的写锁。
bool move_image_locked(core::Store& store, core::ImageItem& item,
                       const std::string& target_folder,
                       const std::vector<std::string>& extra_tags,
                       core::json& log_out, std::string& error_out);
bool trash_image_locked(core::Store& store, const std::string& relative, std::string& error);
std::optional<core::ImageItem> import_image_locked(
    core::Store& store, const std::filesystem::path& staged, const std::string& folder,
    const std::string& filename, const std::vector<std::string>& tags,
    bool overwrite, bool& skipped, std::string& error, bool defer_save = false);

} // namespace sakura::api
