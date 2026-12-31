#include "paths.hpp"
#include "admin_routes.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"
#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <mutex>
#include <sstream>
#include <stdexcept>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#endif

namespace sakura::api {
namespace fs = std::filesystem;
using core::json;
using core::ImageItem;
using core::Store;
using http::Request;
using http::Response;

namespace {

bool reply(Response& resp, const json& body, int status = 200) {
    resp.json(status, body.dump(-1, ' ', false, json::error_handler_t::replace));
    resp.set_header("Cache-Control", "no-store");
    return true;
}

bool fail(Response& resp, int status, const std::string& message) {
    return reply(resp, {{"ok", false}, {"error", message}}, status);
}

std::string string_field(const json& object, const char* key) {
    auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>() : std::string{};
}

std::vector<std::string> strings(const json& object, const char* key, size_t limit = 3000) {
    std::vector<std::string> result;
    std::unordered_set<std::string> seen;
    auto it = object.find(key);
    if (it == object.end() || !it->is_array()) return result;
    for (const auto& value : *it) {
        if (!value.is_string()) continue;
        auto val = sakura::util::trim(value.get<std::string>());
        if (!val.empty() && seen.insert(val).second) result.push_back(std::move(val));
        if (result.size() == limit) break;
    }
    return result;
}

bool safe_segment(const std::string& segment) {
    return !segment.empty() && segment != "." && segment != ".." &&
        segment.find_first_of("\\/:*?\"<>|") == std::string::npos &&
        std::none_of(segment.begin(), segment.end(), [](unsigned char c) { return c < 32; });
}

struct PathValidationError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

// 写操作只允许在指定根目录下的真实目录中执行。
fs::path safe_under(const fs::path& root, std::string relative) {
    std::replace(relative.begin(), relative.end(), '\\', '/');
    fs::path out = root;
    std::istringstream parts(relative);
    for (std::string part; std::getline(parts, part, '/');) {
        if (!safe_segment(part)) throw PathValidationError("路径不合法");
        out /= path_from_utf8(part);
        if (fs::is_symlink(fs::symlink_status(out))) throw PathValidationError("不允许操作链接路径");
    }
    return out;
}

fs::path available(fs::path path) {
    auto candidate = path;
    for (int index = 2; fs::exists(fs::symlink_status(candidate)); ++index) {
        candidate = path.parent_path() / (path.stem().native() +
            path_from_utf8(" (" + std::to_string(index) + ")").native() + path.extension().native());
    }
    return candidate;
}

void move_without_overwrite(const fs::path& source, const fs::path& target) {
    // 硬链接可在同一卷上原子占用目标。跨卷或不支持链接时复制，仍不覆盖。
    std::error_code error;
    fs::create_hard_link(source, target, error);
    if (error) fs::copy_file(source, target);
    if (fs::remove(source, error) && !error) return;
    sakura::util::remove_quiet(target);
    throw std::runtime_error("无法删除原文件");
}

struct TemporaryFile {
    fs::path path;
    ~TemporaryFile() { sakura::util::remove_quiet(path); }
};

void write_upload(const fs::path& path, const std::string& bytes) {
    std::ofstream out(path, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) throw std::runtime_error("写入文件失败");
}

void library_changed(Store& store) {
    store.rebuild_index_map_locked();
    ++store.revision_;
    store.save_library_locked();
}

void add_tag(std::vector<std::string>& tags, const std::string& raw) {
    auto tag = sakura::util::trim(raw);
    auto lower = core::to_lower_ascii(tag);
    if (!tag.empty() && std::none_of(tags.begin(), tags.end(), [&](const auto& t) {
        return core::to_lower_ascii(t) == lower;
    })) tags.push_back(std::move(tag));
}

std::vector<std::string> folder_tags(const std::string& folder) {
    std::vector<std::string> tags;
    std::istringstream parts(folder);
    for (std::string part; std::getline(parts, part, '/');) add_tag(tags, part);
    return tags;
}

ImageItem inspect(const fs::path& file) {
    auto info = img::probe_image(utf8_path(file));
    if (!info.valid) throw std::runtime_error("这个文件不是有效的图片");
    ImageItem item;
    item.id = crypto::sha256_file_prefix16_hex(utf8_path(file));
    if (item.id.empty()) throw std::runtime_error("无法计算图片指纹");
    item.size = static_cast<int64_t>(fs::file_size(file));
    item.width = info.width;
    item.height = info.height;
    item.orientation = info.orientation;
    item.added_utc = item.modified_utc = item.observed_utc = core::now_utc_iso();
    return item;
}

void set_path(ImageItem& item, const Store& store, const fs::path& file) {
    item.path = utf8_path(file.lexically_relative(store.paths().source_root));
    item.folder = utf8_path(path_from_utf8(item.path).parent_path());
}

std::string normalized_filename(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    return sakura::util::trim(name.substr(name.find_last_of('/') + 1));
}

fs::path trash_index(const Store& store) {
    return store.paths().trash_dir / "trash.json";
}

json load_trash(const Store& store) {
    json entries = json::array();
    if (std::ifstream input(trash_index(store), std::ios::binary); input) {
        auto list = json::parse(input, nullptr, false);
        if (!list.is_array()) throw std::runtime_error("回收站索引无法读取");
        for (auto entry : list) {
            for (auto [lower, upper] : {std::pair{"trashName", "TrashName"}, {"originalPath", "OriginalPath"},
                 {"fileName", "FileName"}, {"size", "Size"}, {"deletedUtc", "DeletedUtc"}}) {
                if (!entry.contains(lower) && entry.contains(upper)) entry[lower] = entry[upper];
            }
            auto name = string_field(entry, "trashName");
            if (safe_segment(name) && fs::is_regular_file(fs::symlink_status(store.paths().trash_dir / path_from_utf8(name))))
                entries.push_back(std::move(entry));
        }
    }
    // 早期 C++ 版本只移动文件，没有写 trash.json。
    for (const auto& file : fs::directory_iterator(store.paths().trash_dir)) {
        auto name = utf8_path(file.path().filename());
        if (!fs::is_regular_file(file.symlink_status()) || !img::is_supported_image_ext(name)) continue;
        if (std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return string_field(entry, "trashName") == name;
        })) continue;
        auto filename = name;
        auto underscore = name.find('_');
        if (underscore != std::string::npos && underscore == 10 &&
            name.substr(0, underscore).find_first_not_of("0123456789") == std::string::npos)
            filename = name.substr(underscore + 1);
        entries.push_back({{"trashName", name}, {"originalPath", filename}, {"fileName", filename},
                           {"size", file.file_size()}, {"deletedUtc", ""}});
    }
    return entries;
}

void save_trash(const Store& store, const json& entries) {
    const auto index = trash_index(store);
    auto tmp = index;
    tmp += "." + crypto::random_hex(6) + ".tmp";
    TemporaryFile temp{std::move(tmp)};
    write_upload(temp.path, entries.dump(2));
    std::error_code error;
    if (!sakura::util::replace_file_atomic(temp.path, index, error))
        throw std::runtime_error("文件操作失败");
}

} // namespace

std::optional<std::string> normalize_target_folder(std::string folder) {
    folder = sakura::util::trim(folder);
    if (http::url_decode(folder).find("..") != std::string::npos) return std::nullopt;
    std::replace(folder.begin(), folder.end(), '\\', '/');
    if (folder.empty()) return folder;
    auto slash = folder.find('/');
    if (slash == std::string::npos) return safe_segment(folder) ? std::optional(folder) : std::nullopt;
    auto first = sakura::util::trim(folder.substr(0, slash));
    auto second = sakura::util::trim(folder.substr(slash + 1));
    if (!safe_segment(first) || !safe_segment(second)) return std::nullopt;
    return first + "/" + second;
}

std::optional<ImageItem> import_image_locked(
    Store& store, const fs::path& staged, const std::string& wanted_folder,
    const std::string& filename, const std::vector<std::string>& tags,
    bool overwrite, bool& skipped, std::string& error, bool defer_save) {
    skipped = false;
    auto folder = normalize_target_folder(wanted_folder);
    auto name = normalized_filename(filename);
    if (!folder || !safe_segment(name) || !img::is_supported_image_ext(name)) {
        error = !folder ? "目标文件夹名不合法" : "文件名或图片格式不支持";
        return std::nullopt;
    }
    try {
        fs::path import_src = staged;
        TemporaryFile opt_cleanup;
        const char* opt_env = std::getenv("SAKURA_STORAGE_OPTIMIZE");
        if (!opt_env || std::string(opt_env) != "0") {
            std::error_code sz_ec;
            const auto sz = fs::file_size(staged, sz_ec);
            if (!sz_ec && sz >= 262144) {
                auto opt = img::optimize_storage_image(utf8_path(staged), 88, false, 15, false);
                if (opt.applied && !opt.final_path.empty()) {
                    import_src = path_from_utf8(opt.final_path);
                    if (import_src != staged) opt_cleanup.path = import_src;
                    const auto new_ext = utf8_path(import_src.extension());
                    if (!new_ext.empty() && utf8_path(path_from_utf8(name).extension()) != new_ext) {
                        auto p = path_from_utf8(name);
                        p.replace_extension(import_src.extension());
                        name = utf8_path(p);
                    }
                }
            }
        }
        auto item = inspect(import_src);
        auto duplicate = store.id_to_idx_.find(item.id);
        if (duplicate != store.id_to_idx_.end()) {
            skipped = true;
            return store.images_[duplicate->second];
        }
        auto dir = safe_under(store.paths().source_root, *folder);
        fs::create_directories(dir);
        auto target = dir / path_from_utf8(name);
        if (!overwrite) target = available(target);
        auto status = fs::symlink_status(target);
        if (fs::exists(status) && !fs::is_regular_file(status)) throw std::runtime_error("无法写入目标文件");
        set_path(item, store, target);
        item.tags = folder_tags(item.folder);
        for (const auto& tag : tags) add_tag(item.tags, tag);
        bool removed_old = false;
        if (overwrite && fs::exists(status)) {
            // 验证完成后才替换旧文件。临时文件与目标在同一卷。
            TemporaryFile temp{dir / (".upload-" + crypto::random_hex(12) + ".tmp")};
            fs::copy_file(import_src, temp.path);
            std::error_code replace_error;
            if (!sakura::util::replace_file_atomic(temp.path, target, replace_error))
                throw std::runtime_error("文件操作失败");
            removed_old = std::erase_if(store.images_, [&](const auto& old) { return old.path == item.path; }) > 0;
        } else {
            fs::copy_file(import_src, target);
        }
        store.images_.push_back(item);
        if (!defer_save) {
            library_changed(store);
        } else if (removed_old) {
            store.rebuild_index_map_locked();
        } else {
            store.id_to_idx_[item.id] = store.images_.size() - 1;
        }
        return item;
    } catch (const std::exception& ex) {
        error = ex.what();
        return std::nullopt;
    }
}

bool trash_image_locked(Store& store, const std::string& relative, std::string& error) {
    try {
        const auto source = safe_under(store.paths().source_root, relative);
        if (!fs::is_regular_file(source) || !img::is_supported_image_ext(relative))
            throw std::runtime_error("图片文件不存在");
        auto entries = load_trash(store);
        auto name = "trash-" + crypto::random_hex(8) + utf8_path(source.extension());
        auto target = store.paths().trash_dir / name;
        entries.push_back({{"trashName", name}, {"originalPath", relative},
            {"fileName", utf8_path(source.filename())}, {"size", fs::file_size(source)}, {"deletedUtc", core::now_utc_iso()}});
        auto image = std::find_if(store.images_.begin(), store.images_.end(),
            [&](const auto& item) { return item.path == relative; });
        if (image != store.images_.end()) {
            entries.back()["tags"] = image->tags;
            entries.back()["visible"] = image->visible;
            entries.back()["addedUtc"] = image->added_utc;
        }
        // 先登记，再移动；失败时源文件仍在，列表自动隐藏未移动的条目。
        save_trash(store, entries);
        move_without_overwrite(source, target);
        if (image != store.images_.end()) {
            store.images_.erase(image);
            library_changed(store);
        }
        if (source.parent_path() != store.paths().source_root) {
            std::error_code ignored;
            fs::remove(source.parent_path(), ignored);
        }
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}

namespace {

bool users(Store& store, const Request& req, Response& resp, const json& body) {
    const auto tail = req.path.substr(std::string("/api/admin/users/").size());
    const auto slash = tail.find('/');
    const auto id = tail.substr(0, slash);
    const auto action = slash == std::string::npos ? std::string{} : tail.substr(slash + 1);
    if (!((req.method == "DELETE" && action.empty()) ||
          (req.method == "POST" && (action == "ban" || action == "unban" || action == "reset-password"))))
        return false;
    const auto find_user = [&] {
        return std::find_if(store.users_.begin(), store.users_.end(), [&](const auto& u) { return u.id == id; });
    };
    if (action == "reset-password") {
        {
            std::shared_lock lock(store.mutex());
            if (find_user() == store.users_.end()) return fail(resp, 400, "账号不存在");
        }
        const auto password = crypto::generate_password();
        auto [hash, salt] = crypto::hash_password(password);
        std::unique_lock lock(store.mutex());
        auto user = find_user();
        if (user == store.users_.end()) return fail(resp, 400, "账号不存在");
        user->password_hash = hash;
        user->salt = salt;
        user->iterations = crypto::kDefaultPbkdf2Iterations;
        user->password_reset_utc = core::now_utc_iso();
        store.save_users_locked();
        return reply(resp, {{"ok", true}, {"id", id}, {"tempPassword", password},
            {"note", "请通过可靠渠道把临时口令单独发给本人，并让他登录后立即改成自己的口令。"}});
    }
    std::unique_lock lock(store.mutex());
    auto user = find_user();
    if (user == store.users_.end()) return fail(resp, 400, "账号不存在");
    json result = {{"ok", true}, {"id", id}};
    if (action == "ban") {
        auto reason = sakura::util::trim(string_field(body, "reason"));
        if (reason.empty()) return fail(resp, 400, "封禁必须填写原因");
        if (sakura::util::utf8_codepoints(reason) > 200) return fail(resp, 400, "封禁原因最多 200 个字符");
        if (user->banned) return fail(resp, 400, "这个账号已经处于封禁状态");
        user->ban_reason = reason;
        user->banned = true;
        user->banned_utc = core::now_utc_iso();
        result["banned"] = true;
    } else if (action == "unban") {
        if (!user->banned) return fail(resp, 400, "这个账号当前没有被封禁");
        user->banned = false;
        user->ban_reason.clear();
        user->banned_utc.clear();
        result["banned"] = false;
    } else {
        std::tm stamp{};
        std::istringstream utc(user->banned_utc);
        utc >> std::get_time(&stamp, "%Y-%m-%dT%H:%M:%S");
        if (!user->banned || utc.fail()) return fail(resp, 400, "只能删除已封禁的账号");
#ifdef _WIN32
        const auto banned_at = _mkgmtime(&stamp);
#else
        const auto banned_at = timegm(&stamp);
#endif
        auto remaining = banned_at + 3600 - std::time(nullptr);
        if (remaining > 0) return fail(resp, 400,
            "封禁未满 1 小时，还需等待 " + std::to_string((remaining + 59) / 60) + " 分钟");
        store.users_.erase(user);
        bool reviews_changed = false;
        const auto now = core::now_utc_iso();
        for (auto& entry : store.permissions_) {
            if (entry.user_id != id || entry.status != "pending") continue;
            entry.status = "rejected";
            entry.reviewed_by = store.admin_.username;
            entry.reviewed_utc = now;
            entry.reject_reason = "账号已删除，申请自动作废";
            reviews_changed = true;
        }
        if (reviews_changed) store.save_reviews_locked();
        result["deleted"] = true;
    }
    store.save_users_locked(true);
    return reply(resp, result);
}

bool move_images(Store& store, Response& resp, const json& body) {
    auto ids = strings(body, "ids");
    if (ids.empty()) return fail(resp, 400, "未选择任何图片");
    auto folder = normalize_target_folder(string_field(body, "targetFolder"));
    if (!folder || folder->empty()) return fail(resp, 400, "目标文件夹名不合法");
    auto tags = strings(body, "extraTags");
    const auto dir = safe_under(store.paths().source_root, *folder);
    fs::create_directories(dir);
    json results = json::array();
    std::vector<json> logs;
    logs.reserve(ids.size());
    int moved = 0;
    for (const auto& id : ids) {
        json result = {{"id", id}, {"ok", false}};
        auto found = store.id_to_idx_.find(id);
        if (found == store.id_to_idx_.end()) {
            result["error"] = "图片不在索引中";
        } else {
            auto& item = store.images_[found->second];
            json log = {{"id", id}, {"from", item.path}, {"fromFolder", item.folder}, {"toFolder", *folder},
                        {"tagsBefore", item.tags}, {"atUtc", core::now_utc_iso()}, {"error", nullptr}};
            try {
                const auto from = item.path;
                const auto source = safe_under(store.paths().source_root, from);
                if (!fs::is_regular_file(source)) throw std::runtime_error("源文件不存在");
                auto target = source.parent_path() == dir ? source : available(dir / source.filename());
                if (source != target) move_without_overwrite(source, target);
                const auto previous_tags = folder_tags(item.folder);
                std::erase_if(item.tags, [&](const auto& tag) {
                    return std::find(previous_tags.begin(), previous_tags.end(), tag) != previous_tags.end();
                });
                set_path(item, store, target);
                for (const auto& tag : folder_tags(item.folder)) add_tag(item.tags, tag);
                for (const auto& tag : tags) add_tag(item.tags, tag);
                bool renamed = source.filename() != target.filename();
                log.update({{"to", item.path}, {"fileName", item.file_name()}, {"renamed", renamed}, {"tagsAfter", item.tags}});
                result.update({{"ok", true}, {"path", item.path}, {"from", from}, {"renamed", renamed}, {"tagsAfter", item.tags}});
                ++moved;
            } catch (const std::exception& ex) {
                log.update({{"to", "(失败)"}, {"error", ex.what()}});
                result["error"] = ex.what();
            }
            logs.push_back(std::move(log));
        }
        results.push_back(result);
    }
    if (!logs.empty()) store.append_move_logs_locked(logs);
    if (moved) library_changed(store);
    return reply(resp, {{"ok", moved == static_cast<int>(ids.size())}, {"moved", moved},
                        {"failed", ids.size() - moved}, {"target", *folder}, {"results", results}});
}

bool upload_images(Store& store, const Request& req, Response& resp) {
    const auto start = std::chrono::steady_clock::now();
    std::unordered_map<std::string, std::string> fields;
    std::vector<http::MultipartFile> files;
    if (!req.parse_multipart(fields, files)) return fail(resp, 400, "请求必须是 multipart/form-data");
    std::erase_if(files, [](const auto& file) { return file.data.empty(); });
    if (files.empty()) return fail(resp, 400, "没有收到任何文件");
    if (files.size() > 500) return fail(resp, 400, "单次最多 500 个文件");
    auto folder = normalize_target_folder(req.query_param("folder", fields["folder"]));
    if (!folder) return fail(resp, 400, "目标文件夹名不合法");
    bool overwrite = req.query_param("overwrite") == "true" || core::to_lower_ascii(fields["overwrite"]) == "true";
    const auto tags = core::split_tags(fields.contains("tags") ? fields["tags"] : req.query_param("tags"));
    if (tags.size() > 20) return fail(resp, 400, "单次最多指定 20 个标签");

    int added = 0, skipped = 0, failed = 0;
    json results = json::array();
    for (const auto& file : files) {
        json result = {{"name", normalized_filename(file.filename)}, {"ok", false}, {"skipped", false},
                       {"id", nullptr}, {"savedAs", nullptr}, {"relativePath", nullptr}, {"error", nullptr}};
        try {
            TemporaryFile staged{store.paths().data_dir / (".upload-" + crypto::random_hex(12) + utf8_path(path_from_utf8(file.filename).extension()))};
            write_upload(staged.path, file.data);
            bool duplicate;
            std::string error;
            auto item = import_image_locked(store, staged.path, *folder, file.filename, tags, overwrite, duplicate, error, true);
            if (!item) {
                ++failed;
                result["error"] = error;
            } else {
                result.update({{"ok", true}, {"skipped", duplicate}, {"id", item->id},
                               {"savedAs", item->file_name()}, {"relativePath", item->path}});
                if (duplicate) ++skipped;
                else ++added;
            }
        } catch (const std::exception& ex) {
            ++failed;
            result["error"] = ex.what();
        }
        results.push_back(result);
    }
    if (added > 0) library_changed(store);
    return reply(resp, {{"ok", failed == 0}, {"added", added}, {"skipped", skipped}, {"failed", failed},
                        {"folder", *folder}, {"tags", tags}, {"reviewed", false}, {"total", files.size()},
                        {"seconds", std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count()},
                        {"files", results}});
}

bool delete_images(Store& store, Response& resp, const json& body) {
    auto paths = strings(body, "paths", 2000);
    for (const auto& id : strings(body, "ids", 2000)) {
        if (paths.size() >= 2000) break;
        auto entry = store.id_to_idx_.find(id);
        if (entry != store.id_to_idx_.end()) paths.push_back(store.images_[entry->second].path);
    }
    if (paths.empty()) return fail(resp, 400, "没有指定要删除的图片");
    json files = json::array();
    std::unordered_set<std::string> seen, removed_ids;
    int deleted = 0, failed = 0;
    for (auto path : paths) {
        std::replace(path.begin(), path.end(), '\\', '/');
        if (!seen.insert(path).second) continue;
        auto image = std::find_if(store.images_.begin(), store.images_.end(), [&](const auto& item) { return item.path == path; });
        std::string id = image != store.images_.end() ? image->id : "";
        std::string error;
        bool ok = trash_image_locked(store, path, error);
        if (ok) {
            ++deleted;
            if (!id.empty()) removed_ids.insert(id);
        } else ++failed;
        files.push_back({{"path", path}, {"ok", ok}, {"error", ok ? json(nullptr) : json(error)}});
    }
    auto stale = [&](const auto& entry) { return removed_ids.contains(entry.image_id); };
    if (std::erase_if(store.suggestions_, stale) + std::erase_if(store.deletions_, stale) > 0)
        store.save_reviews_locked();
    return reply(resp, {{"ok", failed == 0}, {"deleted", deleted}, {"failed", failed},
                        {"trash", utf8_path(store.paths().trash_dir)}, {"files", files},
                        {"note", "文件已移入回收站，可在「回收站」里恢复"}});
}

bool trash(Store& store, Response& resp, const std::string& operation, const json& body) {
    auto entries = load_trash(store);
    if (operation == "list") {
        uintmax_t bytes = 0;
        for (auto& entry : entries) {
            const auto name = string_field(entry, "trashName");
            const auto size = fs::file_size(store.paths().trash_dir / path_from_utf8(name));
            entry["size"] = size;
            bytes += size;
            entry["url"] = "/api/visitor/trash/" + sakura::util::url_encode(name, false);
        }
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            return string_field(a, "deletedUtc") > string_field(b, "deletedUtc");
        });
        return reply(resp, {{"count", entries.size()}, {"bytes", bytes},
                            {"dir", utf8_path(store.paths().trash_dir)}, {"entries", entries}});
    }
    if (operation == "empty") {
        uintmax_t bytes = 0;
        int removed = 0;
        json remaining = json::array();
        for (const auto& entry : entries) {
            std::error_code error;
            auto path = store.paths().trash_dir / path_from_utf8(string_field(entry, "trashName"));
            auto size = fs::file_size(path, error);
            if (!error && fs::remove(path, error)) {
                bytes += size;
                ++removed;
            } else remaining.push_back(entry);
        }
        save_trash(store, remaining);
        return reply(resp, {{"ok", remaining.empty()}, {"removed", removed}, {"bytes", bytes}, {"failed", remaining.size()}});
    }
    auto names = strings(body, "names", 2000);
    if (names.empty()) return fail(resp, 400, "没有指定要恢复的条目");
    json details = json::array();
    int restored = 0;
    for (const auto& name : names) {
        auto entry = std::find_if(entries.begin(), entries.end(), [&](const auto& row) {
            return string_field(row, "trashName") == name;
        });
        if (entry == entries.end()) {
            details.push_back({{"name", name}, {"ok", false}, {"error", "回收站里没有这一条"}});
            continue;
        }
        try {
            auto source = safe_under(store.paths().trash_dir, name);
            auto relative = string_field(*entry, "originalPath");
            if (relative.empty()) relative = string_field(*entry, "fileName");
            auto destination = available(safe_under(store.paths().source_root, relative));
            auto item = inspect(source);
            set_path(item, store, destination);
            item.tags = folder_tags(item.folder);
            for (const auto& tag : strings(*entry, "tags")) add_tag(item.tags, tag);
            if (auto it = entry->find("visible"); it != entry->end() && it->is_boolean()) item.visible = it->get<bool>();
            auto added = string_field(*entry, "addedUtc");
            if (!added.empty()) item.added_utc = added;
            fs::create_directories(destination.parent_path());
            move_without_overwrite(source, destination);
            if (!store.id_to_idx_.contains(item.id)) {
                store.images_.push_back(item);
                store.id_to_idx_[item.id] = store.images_.size() - 1;
            }
            entries.erase(entry);
            ++restored;
            details.push_back({{"name", name}, {"ok", true}, {"error", nullptr}});
        } catch (const std::exception& ex) {
            details.push_back({{"name", name}, {"ok", false}, {"error", ex.what()}});
        }
    }
    if (restored) {
        library_changed(store);
        save_trash(store, entries);
    }
    return reply(resp, {{"ok", restored > 0}, {"restored", restored}, {"failed", names.size() - restored}, {"details", details}});
}

struct EmptySweep {
    fs::path root;
    bool dry_run;
    std::unordered_set<std::string> exclude;
    std::vector<std::string> removed, junk, protected_dirs, failed;

    bool visit(const fs::path& dir) {
        const auto name = core::to_lower_ascii(utf8_path(dir.filename()));
        const auto relative = utf8_path(dir.lexically_relative(root));
        if (name.starts_with(".") || name.starts_with("$") || name == "node_modules" ||
            name == "data" || name == "thumbs" || name == "logs" || name == "bin" || name == "obj") return false;
        if (exclude.contains(name)) {
            protected_dirs.push_back(relative);
            return false;
        }
        try {
            bool empty = true;
            std::vector<fs::path> junk_files;
            for (const auto& child : fs::directory_iterator(dir)) {
                auto status = child.symlink_status();
                if (fs::is_directory(status)) {
                    if (!visit(child.path())) empty = false;
                } else {
                    auto lower = core::to_lower_ascii(utf8_path(child.path().filename()));
                    if (fs::is_regular_file(status) && (lower == "thumbs.db" || lower == "ehthumbs.db" ||
                        lower == "desktop.ini" || lower == ".ds_store")) junk_files.push_back(child.path());
                    else empty = false;
                }
            }
            if (!empty) return false;
            for (const auto& file : junk_files) {
                if (!dry_run) fs::remove(file);
                junk.push_back(utf8_path(file.lexically_relative(root)));
            }
            if (!dry_run && !fs::remove(dir)) return false;
            removed.push_back(relative);
            return true;
        } catch (const std::exception& ex) {
            failed.push_back(relative + "：" + ex.what());
            return false;
        }
    }
};

bool clean_empty(Store& store, Response& resp, const json& body) {
    const auto field = body.find("dryRun");
    const bool dry_run = field == body.end() || !field->is_boolean() || field->get<bool>();
    EmptySweep sweep{store.paths().source_root, dry_run, {}, {}, {}, {}, {}};
    for (const auto& name : store.exclude_folders_) sweep.exclude.insert(core::to_lower_ascii(sakura::util::trim(name)));
    if (fs::exists(sweep.root)) {
        for (const auto& child : fs::directory_iterator(sweep.root)) {
            if (fs::is_directory(child.symlink_status())) sweep.visit(child.path());
        }
    }
    return reply(resp, {{"ok", true}, {"dryRun", dry_run}, {"removedFolders", sweep.removed},
                        {"removedJunkFiles", sweep.junk}, {"protectedFolders", sweep.protected_dirs},
                        {"failed", sweep.failed}});
}

bool backgrounds(Store& store, const Request& req, Response& resp) {
    if (req.method == "DELETE") {
        auto id = req.path.substr(std::string("/api/admin/backgrounds/").size());
        auto bg = std::find_if(store.backgrounds_.begin(), store.backgrounds_.end(), [&](const auto& b) { return b.id == id; });
        if (bg == store.backgrounds_.end()) return fail(resp, 404, "背景图不存在");
        auto file = safe_under(store.paths().bg_dir, bg->file_name);
        if (fs::is_regular_file(fs::symlink_status(file))) fs::remove(file);
        store.backgrounds_.erase(bg);
        store.save_backgrounds_locked();
        if (store.settings_.background_id == id) {
            store.settings_.background_id.clear();
            store.save_settings_locked();
        }
        return reply(resp, {{"ok", true}});
    }

    std::unordered_map<std::string, std::string> fields;
    std::vector<http::MultipartFile> files;
    if (!req.parse_multipart(fields, files)) return fail(resp, 400, "请求必须是 multipart/form-data");
    auto file = std::find_if(files.begin(), files.end(), [](const auto& item) { return !item.data.empty(); });
    if (file == files.end()) return fail(resp, 400, "没有收到文件");
    if (file->data.size() > 24 * 1024 * 1024) return fail(resp, 400, "文件过大（上限 24 MB）");
    auto name = normalized_filename(file->filename);
    if (!img::is_supported_image_ext(name)) return fail(resp, 400, "只支持 jpg / png / gif / webp / bmp");

    core::BackgroundItem bg;
    bg.id = crypto::random_hex(8);
    bg.file_name = "bg-" + bg.id + core::to_lower_ascii(utf8_path(path_from_utf8(name).extension()));
    bg.label = utf8_path(path_from_utf8(name).stem());
    bg.source_path = "upload";
    bg.added_utc = core::now_utc_iso();
    bg.bytes = static_cast<int64_t>(file->data.size());
    TemporaryFile temp{store.paths().bg_dir / ("upload-" + bg.file_name)};
    write_upload(temp.path, file->data);
    auto info = img::probe_image(utf8_path(temp.path));
    if (!info.valid) return fail(resp, 400, "这个文件不是有效的图片");
    move_without_overwrite(temp.path, store.paths().bg_dir / bg.file_name);
    store.backgrounds_.push_back(bg);
    store.save_backgrounds_locked();
    if (store.settings_.background_id.empty()) {
        store.settings_.background_id = bg.id;
        store.save_settings_locked();
    }
    return reply(resp, {{"ok", true}, {"id", bg.id}, {"url", "/bg/" + bg.id + "/1600.jpg"},
                        {"w", info.width}, {"h", info.height}});
}

bool reconcile(Store& store, Response& resp) {
    const auto& root = store.paths().source_root;
    std::unordered_set<std::string> excludes{"data", "thumbs", "logs"};
    for (const auto& folder : store.exclude_folders_) excludes.insert(core::to_lower_ascii(sakura::util::trim(folder)));
    std::unordered_set<std::string> indexed, disk;
    for (const auto& item : store.images_) indexed.insert(item.path);
    int skipped_folders = 0;
    if (fs::exists(root)) {
        for (auto it = fs::recursive_directory_iterator(root); it != fs::recursive_directory_iterator(); ++it) {
            auto status = it->symlink_status();
            if (fs::is_directory(status) && excludes.contains(core::to_lower_ascii(utf8_path(it->path().filename())))) {
                it.disable_recursion_pending();
                ++skipped_folders;
            }
            if (fs::is_regular_file(status) && img::is_supported_image_ext(utf8_path(it->path())))
                disk.insert(utf8_path(it->path().lexically_relative(root)));
        }
    }
    json missing = json::array(), not_indexed = json::array(), duplicates = json::array(), unindexed = json::array();
    int missing_count = 0, extra_count = 0, duplicate_count = 0, new_count = 0;
    for (const auto& path : indexed) {
        if (!disk.contains(path) && ++missing_count <= 200) missing.push_back(path);
    }
    for (const auto& path : disk) {
        if (indexed.contains(path)) continue;
        if (++extra_count <= 200) not_indexed.push_back(path);
        auto id = crypto::sha256_file_prefix16_hex(utf8_path(root / path_from_utf8(path)));
        auto twin = store.id_to_idx_.find(id);
        if (!id.empty() && twin != store.id_to_idx_.end()) {
            if (++duplicate_count <= 200) duplicates.push_back({{"diskPath", path}, {"sameContentAs", store.images_[twin->second].path}});
        } else {
            if (++new_count <= 200) unindexed.push_back({{"diskPath", path}, {"reason", "未索引的新文件"}});
        }
    }
    bool healthy = missing_count == 0 && new_count == 0;
    std::string hint = healthy ? "索引与磁盘一致" : "索引与磁盘有差异，点「重新索引」对齐";
    return reply(resp, {{"indexedCount", indexed.size()}, {"diskCount", disk.size()},
        {"missingOnDiskCount", missing_count}, {"notIndexedCount", extra_count}, {"duplicateCount", duplicate_count},
        {"unindexedCount", new_count}, {"missingOnDisk", missing}, {"notIndexed", not_indexed}, {"duplicates", duplicates},
        {"unindexed", unindexed}, {"skippedFolders", skipped_folders}, {"healthy", healthy}, {"hint", hint}});
}

std::deque<std::string> tail_lines(const fs::path& path, size_t limit) {
    std::deque<std::string> lines;
    std::ifstream input(path, std::ios::binary);
    for (std::string line; std::getline(input, line);) {
        if (line.starts_with("\xef\xbb\xbf")) line.erase(0, 3);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (lines.size() == limit) lines.pop_front();
        lines.push_back(std::move(line));
    }
    return lines;
}

bool alive(int pid) {
    if (pid <= 0) return false;
#ifdef _WIN32
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, static_cast<DWORD>(pid));
    if (!process) return false;
    const bool running = WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
    CloseHandle(process);
    return running;
#else
    return kill(pid, 0) == 0 || errno == EPERM;
#endif
}

#ifdef _WIN32
std::wstring quote_arg(const std::wstring& value) {
    std::wstring quoted = L"\"";
    size_t slashes = 0;
    for (wchar_t c : value) {
        if (c == L'\\') {
            ++slashes;
            continue;
        }
        quoted.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
        quoted += c;
        slashes = 0;
    }
    quoted.append(slashes * 2, L'\\');
    return quoted + L'"';
}

PROCESS_INFORMATION launch(const fs::path& cwd, const std::vector<std::wstring>& args, HANDLE output = nullptr) {
    std::wstring command;
    for (const auto& arg : args) command += (command.empty() ? L"" : L" ") + quote_arg(arg);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    if (output) {
        startup.dwFlags |= STARTF_USESTDHANDLES;
        startup.hStdOutput = startup.hStdError = startup.hStdInput = output;
    }
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, output != nullptr, CREATE_NO_WINDOW,
                        nullptr, cwd.c_str(), &startup, &process))
        throw std::runtime_error("同步进程没能启动");
    CloseHandle(process.hThread);
    return process;
}
#endif

bool local_sync(Store& store, const Request& req, Response& resp, const json& body) {
    if (!sakura::util::is_loopback_ip(req.remote_ip) || !req.header("cf-ray").empty() ||
        !req.header("forwarded").empty() || !req.header("x-forwarded-for").empty() ||
        !req.header("cf-connecting-ip").empty())
        return fail(resp, 403, "本机同步只能从这台机器的回环地址发起");

    const auto log_path = store.paths().data_dir / ".local-sync.log";
    int pid = 0;
    std::ifstream(store.paths().data_dir / ".local-sync.pid") >> pid;
    auto lines = tail_lines(log_path, 120);
    bool running = alive(pid);
    if (req.path.ends_with("/status")) {
        bool finished = false;
        json exit_code = nullptr;
        for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
            auto marker = it->find("--- DONE rc=");
            if (marker == std::string::npos) continue;
            finished = true;
            std::istringstream code(it->substr(marker + 12));
            if (int number; code >> number) exit_code = number;
            break;
        }
        return reply(resp, {{"running", running}, {"finished", finished}, {"exitCode", exit_code},
            {"pid", pid > 0 ? json(pid) : json(nullptr)}, {"never", !running && !finished && lines.empty()},
            {"logPath", utf8_path(log_path)}, {"lines", lines}});
    }

    const auto group = core::to_lower_ascii(sakura::util::trim(string_field(body, "group")));
    if (req.method == "POST" && group != "gallery" && group != "settings")
        return fail(resp, 400, "group 只能是 gallery 或 settings");
#ifndef _WIN32
    return fail(resp, 400, "本机同步只在 Windows 上可用（同步脚本会停掉本机站点并重新拉起）");
#else
    const auto& root = store.paths().root;
    auto launcher = root / "scripts/local-sync.ps1";
    auto pull = root / "scripts/pull-live.mjs";
    if (!fs::is_directory(store.paths().source_root) || !fs::is_regular_file(launcher) ||
        !fs::is_regular_file(pull) || !fs::is_directory(root / ".deploy"))
        return fail(resp, 400, "找不到图库目录、同步脚本或 .deploy 目录");
    if (req.method == "GET") {
        TemporaryFile temp{store.paths().data_dir / (".sync-preview-" + crypto::random_hex(8))};
        SECURITY_ATTRIBUTES attrs{sizeof(attrs), nullptr, TRUE};
        HANDLE output = CreateFileW(temp.path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                    &attrs, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
        if (output == INVALID_HANDLE_VALUE) return fail(resp, 500, "无法保存预演日志");
        PROCESS_INFORMATION process{};
        try {
            process = launch(root, {L"node.exe", pull.wstring(), L"--dry-run", L"--force"}, output);
        } catch (...) {
            CloseHandle(output);
            throw;
        }
        CloseHandle(output);
        if (WaitForSingleObject(process.hProcess, 120000) != WAIT_OBJECT_0) {
            TerminateProcess(process.hProcess, 1);
            CloseHandle(process.hProcess);
            return fail(resp, 500, "预演超过 120 秒没有结束");
        }
        DWORD code = 1;
        GetExitCodeProcess(process.hProcess, &code);
        CloseHandle(process.hProcess);
        return reply(resp, {{"ok", code == 0}, {"output", tail_lines(temp.path, 40)}}, code == 0 ? 200 : 500);
    }
    static std::mutex launch_lock;
    static int launched_pid = 0;
    std::lock_guard guard(launch_lock);
    std::ifstream(store.paths().data_dir / ".local-sync.pid") >> pid;
    if (alive(pid) || alive(launched_pid)) return fail(resp, 429, "已经有一次同步在跑，等它结束再点");
    auto password = sakura::util::trim(string_field(body, "password"));
    if (group == "gallery" && password.empty()) {
        std::ifstream input(root / ".deploy/admin-password.txt", std::ios::binary);
        std::getline(input, password);
        if (sakura::util::trim(password).empty()) return fail(resp, 400, "同步图库需要线上管理员口令");
        // pull-live.mjs 会直接读取 .deploy/admin-password.txt。
        password.clear();
    }
    std::vector<std::wstring> args{L"powershell.exe", L"-NoProfile", L"-ExecutionPolicy", L"Bypass", L"-File",
        launcher.wstring(), L"-Group", path_from_utf8(group).wstring(), L"-Root", root.wstring()};
    if (!password.empty()) {
        args.emplace_back(L"-Password");
        args.push_back(path_from_utf8(password).wstring());
    }
    auto process = launch(root, args);
    launched_pid = static_cast<int>(process.dwProcessId);
    CloseHandle(process.hProcess);
    return reply(resp, {{"ok", true}, {"group", group}, {"logPath", utf8_path(log_path)},
                        {"note", "同步已在本机后台开始，站点将在同步完成后重新启动。"}});
#endif
}

} // namespace

bool admin_routes(Store& store, const Request& req, Response& resp) {
    const std::string prefix = "/api/admin/";
    if (!req.path.starts_with(prefix)) return false;
    const auto route = req.path.substr(prefix.size());
    const bool post = req.method == "POST";
    const bool get = req.method == "GET";
    const bool multipart = post && (route == "images/upload" || route == "backgrounds");
    try {
        auto body = json::object();
        if (!get && req.method != "DELETE" && !multipart && !req.body.empty()) {
            body = json::parse(req.body, nullptr, false);
            if (!body.is_object()) body = json::object();
        }
        if (route.starts_with("users/")) return users(store, req, resp, body);
        if ((post && route == "local-sync") || (get && (route == "local-sync/preview" || route == "local-sync/status")))
            return local_sync(store, req, resp, body);
        if (get && (route == "reconcile" || route == "trash")) {
            std::shared_lock lock(store.mutex());
            if (route == "reconcile") return reconcile(store, resp);
            return trash(store, resp, "list", body);
        }
        if ((post && route == "backgrounds") || (req.method == "DELETE" && route.starts_with("backgrounds/"))) {
            std::unique_lock lock(store.mutex());
            return backgrounds(store, req, resp);
        }
        if (!post || (route != "images/upload" && route != "images/delete" && route != "images/move" &&
            route != "trash/restore" && route != "trash/empty" && route != "folders/clean-empty")) return false;
        std::unique_lock lock(store.mutex());
        if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
        if (route == "images/upload") return upload_images(store, req, resp);
        if (route == "images/delete") return delete_images(store, resp, body);
        if (route == "images/move") return move_images(store, resp, body);
        if (route == "folders/clean-empty") return clean_empty(store, resp, body);
        return trash(store, resp, route == "trash/restore" ? "restore" : "empty", body);
    } catch (const PathValidationError& ex) {
        return fail(resp, 400, ex.what());
    } catch (const fs::filesystem_error& ex) {
        std::cerr << "admin_routes: " << ex.what() << '\n';
        return fail(resp, 500, "文件操作失败");
    } catch (const std::exception& ex) {
        std::cerr << "admin_routes: " << ex.what() << '\n';
        return fail(resp, 500, "服务器内部错误");
    }
}

} // namespace sakura::api
