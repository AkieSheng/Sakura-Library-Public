#include "paths.hpp"
#include "admin_routes.hpp"
#include "crypto.hpp"
#include "route_common.hpp"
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
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <csignal>
#endif

namespace sakura::api {
namespace fs = std::filesystem;
using core::ImageItem;
using core::Store;
using http::Request;
using http::Response;

namespace {

bool fail(Response& resp, int status, const std::string& message) {
    return reply_json(resp, {{"ok", false}, {"error", message}}, status);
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

std::vector<std::string> unique_extra_folders(std::vector<std::string> folders, const std::string& main_folder) {
    std::unordered_set<std::string> seen{core::to_lower_ascii(main_folder)};
    std::erase_if(folders, [&](const auto& folder) {
        return !seen.insert(core::to_lower_ascii(folder)).second;
    });
    return folders;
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
    const auto index_path = trash_index(store);
    std::error_code exists_ec;
    const bool has_index = fs::exists(index_path, exists_ec);
    if (exists_ec) throw std::runtime_error("回收站索引无法读取");
    if (has_index) {
        std::ifstream input(index_path, std::ios::binary);
        if (!input) throw std::runtime_error("回收站索引无法读取");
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
    std::error_code dir_ec;
    for (auto it = fs::directory_iterator(store.paths().trash_dir, fs::directory_options::skip_permission_denied, dir_ec);
         !dir_ec && it != fs::directory_iterator(); it.increment(dir_ec)) {
        const auto& file = *it;
        auto name = utf8_path(file.path().filename());
        std::error_code st_ec;
        const auto status = file.symlink_status(st_ec);
        if (st_ec || !fs::is_regular_file(status) || !img::is_supported_image_ext(name)) continue;
        if (std::any_of(entries.begin(), entries.end(), [&](const auto& entry) {
            return string_field(entry, "trashName") == name;
        })) continue;
        auto filename = name;
        auto underscore = name.find('_');
        if (underscore != std::string::npos && underscore == 10 &&
            name.substr(0, underscore).find_first_not_of("0123456789") == std::string::npos)
            filename = name.substr(underscore + 1);
        std::error_code sz_ec;
        const auto fsize = file.file_size(sz_ec);
        entries.push_back({{"trashName", name}, {"originalPath", filename}, {"fileName", filename},
                           {"size", sz_ec ? 0 : fsize}, {"deletedUtc", ""}});
    }
    return entries;
}

void save_trash(const Store& store, const json& entries) {
    core::write_file_atomic(trash_index(store), entries.dump(2), false);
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

static std::string resolve_existing_folder_locked(const Store& store, const std::string& folder) {
    if (folder.empty()) return folder;
    std::vector<std::string> segments;
    auto slash = folder.find('/');
    if (slash == std::string::npos) {
        segments.push_back(folder);
    } else {
        segments.push_back(folder.substr(0, slash));
        segments.push_back(folder.substr(slash + 1));
    }
    fs::path cur = store.paths().source_root;
    bool keep_descending = true;
    for (auto& seg : segments) {
        if (!keep_descending) break;
        std::error_code ec;
        const fs::path exact = cur / path_from_utf8(seg);
        const auto st = fs::symlink_status(exact, ec);
        if (!ec && fs::is_directory(st) && !fs::is_symlink(st)) {
            cur = exact;
            continue;
        }
        const std::string wanted = core::to_lower_ascii(seg);
        bool matched = false;
        ec.clear();
        for (const auto& entry : fs::directory_iterator(cur, ec)) {
            std::error_code est_ec;
            const auto est = entry.symlink_status(est_ec);
            if (est_ec || !fs::is_directory(est) || fs::is_symlink(est)) continue;
            const std::string name = utf8_path(entry.path().filename());
            if (core::to_lower_ascii(name) == wanted) {
                seg = name;
                cur = entry.path();
                matched = true;
                break;
            }
        }
        if (!matched) keep_descending = false;
    }
    return segments.size() == 1 ? segments[0] : (segments[0] + "/" + segments[1]);
}

bool move_image_locked(Store& store, ImageItem& item, const std::string& target_folder,
                       const std::vector<std::string>& extra_tags, json& log_out, std::string& error_out) {
    const std::string resolved_folder = resolve_existing_folder_locked(store, target_folder);
    error_out.clear();
    log_out = {{"id", item.id}, {"from", item.path}, {"fromFolder", item.folder}, {"toFolder", resolved_folder},
               {"tagsBefore", item.tags}, {"atUtc", core::now_utc_iso()}, {"error", nullptr}};
    try {
        const auto& root = store.paths().source_root;
        const auto source = safe_under(root, item.path);
        if (!fs::is_regular_file(source)) throw std::runtime_error("源文件不存在");
        const auto dir = safe_under(root, resolved_folder);
        fs::create_directories(dir);
        const auto target = source.parent_path() == dir ? source : available(dir / source.filename());
        if (source != target) move_without_overwrite(source, target);
        const auto previous_tags = core::folder_tags(item.folder);
        std::unordered_set<std::string> prev_keys;
        for (const auto& pt : previous_tags) prev_keys.insert(core::to_lower_ascii(pt));
        std::erase_if(item.tags, [&](const auto& tag) {
            return prev_keys.contains(core::to_lower_ascii(tag));
        });
        set_path(item, store, target);
        item.extra_folders = unique_extra_folders(std::move(item.extra_folders), item.folder);
        std::vector<std::string> to_add = store.folder_tags_for_locked(item.folder);
        to_add.insert(to_add.end(), extra_tags.begin(), extra_tags.end());
        for (const auto& tag : store.expand_implies_locked(to_add)) {
            add_tag(item.tags, store.canonicalize_tag_locked(tag));
        }
        std::sort(item.tags.begin(), item.tags.end(), [](const auto& a, const auto& b) {
            return core::to_lower_ascii(a) < core::to_lower_ascii(b);
        });
        log_out.update({{"to", item.path}, {"fileName", item.file_name()},
                        {"renamed", source.filename() != target.filename()}, {"tagsAfter", item.tags}});
        return true;
    } catch (const std::exception& ex) {
        error_out = ex.what();
        log_out.update({{"to", "(失败)"}, {"error", error_out}});
        return false;
    }
}

PreparedUpload prepare_staged_upload(const fs::path& staged, const std::string& wanted_folder,
                                     const std::string& filename) {
    PreparedUpload out;
    auto folder = normalize_target_folder(wanted_folder);
    auto name = normalized_filename(filename);
    if (!folder || !safe_segment(name) || !img::is_supported_image_ext(name)) {
        out.error = !folder ? "目标文件夹名不合法" : "文件名或图片格式不支持";
        return out;
    }
    try {
        fs::path import_src = staged;
        const char* opt_env = std::getenv("SAKURA_STORAGE_OPTIMIZE");
        if (!opt_env || std::string(opt_env) != "0") {
            std::error_code sz_ec;
            const auto sz = fs::file_size(staged, sz_ec);
            if (!sz_ec && sz >= 262144) {
                // 在独立私有副本上执行存储优化，避免锁外就地修改或删除共享 review-uploads 文件。
                const auto ext = utf8_path(staged.extension());
                const fs::path priv_copy = staged.parent_path() / (".opt-" + crypto::random_hex(8) + ext);
                std::error_code cp_ec;
                fs::copy_file(staged, priv_copy, fs::copy_options::overwrite_existing, cp_ec);
                if (!cp_ec) {
                    out.opt_cleanup.path = priv_copy;
                    auto opt = img::optimize_storage_image(utf8_path(priv_copy), 88, false, 15, false);
                    if (opt.applied && !opt.final_path.empty()) {
                        import_src = path_from_utf8(opt.final_path);
                        out.opt_cleanup.path = import_src;
                        const auto new_ext = utf8_path(import_src.extension());
                        if (!new_ext.empty() && utf8_path(path_from_utf8(name).extension()) != new_ext) {
                            auto p = path_from_utf8(name);
                            p.replace_extension(import_src.extension());
                            name = utf8_path(p);
                        }
                    }
                }
            }
        }
        out.item = inspect(import_src);
        out.folder = std::move(*folder);
        out.name = std::move(name);
        out.import_src = std::move(import_src);
    } catch (const std::exception& ex) {
        out.error = ex.what();
    }
    return out;
}

std::optional<ImageItem> commit_prepared_upload_locked(
    Store& store, PreparedUpload& prepared, const std::vector<std::string>& tags,
    bool overwrite, bool& skipped, std::string& error, bool defer_save) {
    skipped = false;
    if (!prepared.error.empty()) {
        error = prepared.error;
        return std::nullopt;
    }
    try {
        auto duplicate = store.id_to_idx_.find(prepared.item.id);
        if (duplicate != store.id_to_idx_.end()) {
            skipped = true;
            return store.images_[duplicate->second];
        }
        const std::string resolved_folder = prepared.folder.empty()
            ? prepared.folder
            : resolve_existing_folder_locked(store, prepared.folder);
        auto dir = safe_under(store.paths().source_root, resolved_folder);
        fs::create_directories(dir);
        auto target = dir / path_from_utf8(prepared.name);
        if (!overwrite) target = available(target);
        auto status = fs::symlink_status(target);
        if (fs::exists(status) && !fs::is_regular_file(status)) throw std::runtime_error("无法写入目标文件");
        auto item = prepared.item;
        set_path(item, store, target);
        item.tags = store.folder_tags_for_locked(item.folder);
        for (const auto& tag : store.expand_implies_locked(tags)) add_tag(item.tags, tag);
        std::sort(item.tags.begin(), item.tags.end(), [](const auto& a, const auto& b) {
            return core::to_lower_ascii(a) < core::to_lower_ascii(b);
        });
        bool removed_old = false;
        std::unordered_set<std::string> overwritten_ids;
        if (overwrite && fs::exists(status)) {
            // 验证完成后才替换旧文件。临时文件与目标在同一卷。
            TemporaryFile temp{dir / (".upload-" + crypto::random_hex(12) + ".tmp")};
            fs::copy_file(prepared.import_src, temp.path);
            std::error_code replace_error;
            if (!sakura::util::replace_file_atomic(temp.path, target, replace_error))
                throw std::runtime_error("文件操作失败");
            for (const auto& old : store.images_) {
                if (old.path == item.path) overwritten_ids.insert(old.id);
            }
            removed_old = std::erase_if(store.images_, [&](const auto& old) { return old.path == item.path; }) > 0;
        } else {
            fs::copy_file(prepared.import_src, target);
        }
        store.images_.push_back(item);
        if (!overwritten_ids.empty()) {
            store.rebuild_index_map_locked();
            store.prune_phash_groups_locked(overwritten_ids);
            auto stale = [&](const auto& entry) { return overwritten_ids.contains(entry.image_id); };
            if (std::erase_if(store.suggestions_, stale) + std::erase_if(store.deletions_, stale) > 0) {
                store.save_reviews_locked();
            }
        }
        if (!defer_save) {
            library_changed(store);
            if (!overwritten_ids.empty()) store.prune_orphan_likes_locked();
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

std::optional<ImageItem> import_image_locked(
    Store& store, const fs::path& staged, const std::string& wanted_folder,
    const std::string& filename, const std::vector<std::string>& tags,
    bool overwrite, bool& skipped, std::string& error, bool defer_save) {
    auto prepared = prepare_staged_upload(staged, wanted_folder, filename);
    return commit_prepared_upload_locked(store, prepared, tags, overwrite, skipped, error, defer_save);
}

struct TrashBatchItemResult {
    std::string path;
    std::string id;
    bool ok = false;
    std::string error;
};

std::vector<TrashBatchItemResult> trash_images_batch_locked(
    Store& store, const std::vector<std::string>& raw_paths, bool prune_reviews, bool prune_likes = true) {
    struct PendingTrash {
        std::string relative;
        std::string id;
        std::string trash_name;
        fs::path source;
        fs::path target;
        size_t result_index = 0;
    };
    std::vector<TrashBatchItemResult> outcomes;
    if (raw_paths.empty()) return outcomes;

    json entries = load_trash(store);
    std::vector<PendingTrash> pending;
    std::unordered_map<std::string, size_t> path_to_idx;
    path_to_idx.reserve(store.images_.size());
    for (size_t i = 0; i < store.images_.size(); ++i) path_to_idx[store.images_[i].path] = i;

    std::unordered_set<std::string> seen;
    const auto now = core::now_utc_iso();
    for (auto path : raw_paths) {
        std::replace(path.begin(), path.end(), '\\', '/');
        if (!seen.insert(path).second) continue;
        TrashBatchItemResult outcome;
        outcome.path = path;
        try {
            const auto source = safe_under(store.paths().source_root, path);
            if (!fs::is_regular_file(source) || !img::is_supported_image_ext(path))
                throw std::runtime_error("图片文件不存在");
            PendingTrash job;
            job.relative = path;
            job.source = source;
            job.trash_name = "trash-" + crypto::random_hex(8) + utf8_path(source.extension());
            job.target = store.paths().trash_dir / job.trash_name;
            job.result_index = outcomes.size();
            json entry = {{"trashName", job.trash_name}, {"originalPath", path},
                          {"fileName", utf8_path(source.filename())}, {"size", fs::file_size(source)},
                          {"deletedUtc", now}};
            const auto idx_it = path_to_idx.find(path);
            if (idx_it != path_to_idx.end()) {
                const auto& im = store.images_[idx_it->second];
                job.id = im.id;
                outcome.id = im.id;
                entry["tags"] = im.tags;
                entry["visible"] = im.visible;
                entry["addedUtc"] = im.added_utc;
                if (!im.source_url.empty()) entry["sourceUrl"] = im.source_url;
                if (!im.pixiv_id.empty()) entry["pixivId"] = im.pixiv_id;
                if (!im.danbooru_id.empty()) entry["danbooruId"] = im.danbooru_id;
                if (!im.artist.empty()) entry["artist"] = im.artist;
                if (!im.extra_folders.empty()) entry["extraFolders"] = im.extra_folders;
                if (!im.autotag_checked_utc.empty()) entry["autotagCheckedUtc"] = im.autotag_checked_utc;
            }
            entries.push_back(std::move(entry));
            pending.push_back(std::move(job));
        } catch (const std::exception& ex) {
            outcome.error = ex.what();
        }
        outcomes.push_back(std::move(outcome));
    }

    // 先批量登记并落盘一次 trash.json，再逐文件移动，消除 O(n^2) 重写 library.json 与 trash.json。
    if (!pending.empty()) save_trash(store, entries);
    std::unordered_set<std::string> removed_paths, removed_ids, failed_trash_names;
    for (const auto& job : pending) {
        try {
            move_without_overwrite(job.source, job.target);
            outcomes[job.result_index].ok = true;
            removed_paths.insert(job.relative);
            if (!job.id.empty()) removed_ids.insert(job.id);
            if (job.source.parent_path() != store.paths().source_root) {
                std::error_code ignored;
                fs::remove(job.source.parent_path(), ignored);
            }
        } catch (const std::exception& ex) {
            outcomes[job.result_index].error = ex.what();
            failed_trash_names.insert(job.trash_name);
        }
    }
    if (!failed_trash_names.empty()) {
        json remaining = json::array();
        for (auto& entry : entries) {
            if (!failed_trash_names.contains(string_field(entry, "trashName"))) remaining.push_back(std::move(entry));
        }
        save_trash(store, remaining);
    }
    if (!removed_paths.empty()) {
        std::erase_if(store.images_, [&](const auto& item) { return removed_paths.contains(item.path); });
        store.prune_phash_groups_locked(removed_ids);
        library_changed(store);
        if (prune_likes) store.prune_orphan_likes_locked();
    }
    if (prune_reviews && !removed_ids.empty()) {
        auto stale = [&](const auto& entry) { return removed_ids.contains(entry.image_id); };
        if (std::erase_if(store.suggestions_, stale) + std::erase_if(store.deletions_, stale) > 0)
            store.save_reviews_locked();
    }
    return outcomes;
}

bool trash_image_locked(Store& store, const std::string& relative, std::string& error) {
    const auto outcomes = trash_images_batch_locked(store, {relative}, false);
    if (outcomes.empty()) {
        error = "图片文件不存在";
        return false;
    }
    if (!outcomes[0].ok) {
        error = outcomes[0].error;
        return false;
    }
    return true;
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
        return reply_json(resp, {{"ok", true}, {"id", id}, {"tempPassword", password},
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
    return reply_json(resp, result);
}

bool move_images(Store& store, Response& resp, const json& body) {
    auto ids = strings(body, "ids");
    const bool use_filter = ids.empty() && body.contains("filter") && body["filter"].is_object();
    if (ids.empty() && !use_filter) return fail(resp, 400, "未选择任何图片");
    auto folder = normalize_target_folder(string_field(body, "targetFolder"));
    if (!folder || folder->empty()) return fail(resp, 400, "目标文件夹名不合法");
    *folder = resolve_existing_folder_locked(store, *folder);
    if (use_filter) {
        ids = store.matching_image_ids_locked(parse_admin_filter(body["filter"]));
        if (ids.empty()) return reply_json(resp, {{"ok", true}, {"moved", 0}, {"failed", 0},
                                            {"target", *folder}, {"results", json::array()}});
    }
    auto tags = strings(body, "extraTags");
    json results = json::array();
    std::vector<json> logs;
    logs.reserve(ids.size());
    size_t moved = 0;
    for (const auto& id : ids) {
        json result = {{"id", id}, {"ok", false}};
        auto found = store.id_to_idx_.find(id);
        if (found == store.id_to_idx_.end()) {
            result["error"] = "图片不在索引中";
        } else {
            auto& item = store.images_[found->second];
            json log;
            std::string error;
            if (move_image_locked(store, item, *folder, tags, log, error)) {
                result.update({{"ok", true}, {"path", item.path}, {"from", log["from"]},
                               {"renamed", log["renamed"]}, {"tagsAfter", item.tags}});
                ++moved;
            } else {
                result["error"] = error;
            }
            logs.push_back(std::move(log));
        }
        results.push_back(result);
    }
    if (moved > 0) library_changed(store);
    if (!logs.empty()) store.append_move_logs_locked(logs);
    return reply_json(resp, {{"ok", moved == ids.size()}, {"moved", moved},
                        {"failed", ids.size() - moved}, {"target", *folder}, {"results", results}});
}

bool is_dry_run(const json& body) {
    const auto field = body.find("dryRun");
    return field == body.end() || !field->is_boolean() || field->get<bool>();
}

bool mark_series_folder(Store& store, Response& resp, const json& body) {
    const auto folder = normalize_target_folder(string_field(body, "folder"));
    if (!folder || folder->empty()) return fail(resp, 400, "文件夹名不合法");
    const auto enabled_field = body.find("enabled");
    if (enabled_field == body.end() || !enabled_field->is_boolean())
        return fail(resp, 400, "enabled 必须为布尔值");
    const bool enabled = enabled_field->get<bool>();
    const auto key = core::to_lower_ascii(*folder);
    const auto matches = [&](const auto& value) { return core::to_lower_ascii(value) == key; };
    if (enabled) {
        if (std::none_of(store.series_folders_.begin(), store.series_folders_.end(), matches))
            store.series_folders_.push_back(*folder);
    } else {
        std::erase_if(store.series_folders_, matches);
    }
    store.save_index_options_locked();
    return reply_json(resp, {{"ok", true}, {"folder", *folder}, {"enabled", enabled},
                        {"seriesFolders", store.series_folders_}});
}

bool set_folder_lock(Store& store, Response& resp, const json& body,
                     const std::string& pre_hash, const std::string& pre_salt) {
    const auto folder = normalize_target_folder(string_field(body, "folder"));
    if (!folder || folder->empty()) return fail(resp, 400, "文件夹名不合法");
    const auto enabled_field = body.find("enabled");
    if (enabled_field == body.end() || !enabled_field->is_boolean())
        return fail(resp, 400, "enabled 必须为布尔值");
    const bool enabled = enabled_field->get<bool>();
    auto hint = sakura::util::trim(string_field(body, "hint"));
    if (sakura::util::utf8_codepoints(hint) > 120) return fail(resp, 400, "口令提示最多 120 个字");

    auto* existing = store.find_folder_lock_locked(*folder);
    if (!enabled) {
        const auto key = core::to_lower_ascii(*folder);
        std::erase_if(store.folder_locks_, [&](const auto& lock) { return core::to_lower_ascii(lock.folder) == key; });
        store.save_index_options_locked();
        return reply_json(resp, {{"ok", true}, {"folder", *folder}, {"locked", false}});
    }
    if (!existing && pre_hash.empty()) {
        return fail(resp, 400, "首次为目录加密时请设置至少 4 位密码");
    }
    if (existing) {
        if (!pre_hash.empty()) {
            existing->password_hash = pre_hash;
            existing->salt = pre_salt;
            existing->iterations = crypto::kDefaultPbkdf2Iterations;
            existing->version = crypto::random_hex(8);
        }
        if (body.contains("hint") && body["hint"].is_string()) existing->hint = std::move(hint);
    } else {
        core::FolderLock lock;
        lock.folder = *folder;
        lock.password_hash = pre_hash;
        lock.salt = pre_salt;
        lock.iterations = crypto::kDefaultPbkdf2Iterations;
        lock.version = crypto::random_hex(8);
        lock.hint = std::move(hint);
        store.folder_locks_.push_back(std::move(lock));
    }
    store.save_index_options_locked();
    return reply_json(resp, {{"ok", true}, {"folder", *folder}, {"locked", true}});
}

bool normalize_folder_names(Store& store, Response& resp, const json& body) {
    const auto folder = normalize_target_folder(string_field(body, "folder"));
    if (!folder || folder->empty()) return fail(resp, 400, "文件夹名不合法");
    auto prefix = sakura::util::trim(string_field(body, "prefix"));
    std::replace_if(prefix.begin(), prefix.end(), [](unsigned char c) {
        return c < 32 || std::string_view("\\/:*?\"<>|").find(c) != std::string_view::npos;
    }, '_');
    // 禁止以点开头，避免重索引跳过隐藏文件导致图库静默丢图。
    while (!prefix.empty() && prefix.front() == '.') prefix.erase(prefix.begin());
    if (!prefix.empty()) prefix += '_';

    std::vector<ImageItem*> items;
    for (auto& item : store.images_) {
        if (item.folder == *folder) items.push_back(&item);
    }
    std::sort(items.begin(), items.end(), [](const auto* a, const auto* b) {
        const auto name_a = a->file_name(), name_b = b->file_name();
        return name_a == name_b ? a->id < b->id : core::natural_less(name_a, name_b);
    });

    struct Rename {
        ImageItem* item;
        std::string name;
        fs::path source, target, temporary;
    };
    const bool dry_run = is_dry_run(body);
    const auto digits = std::max<size_t>(3, std::to_string(items.size()).size());
    std::vector<Rename> renames;
    json changes = json::array();
    for (size_t i = 0; i < items.size(); ++i) {
        const auto from = items[i]->file_name();
        const auto ext = core::to_lower_ascii(utf8_path(path_from_utf8(from).extension()));
        const auto number = std::to_string(i + 1);
        auto to = prefix + std::string(digits - number.size(), '0') + number + ext;
        if (from == to) continue;
        if (!dry_run || changes.size() < 500)
            changes.push_back({{"id", items[i]->id}, {"from", from}, {"to", to}});
        renames.push_back({items[i], std::move(to), {}, {}, {}});
    }
    if (dry_run) return reply_json(resp, {{"ok", true}, {"dryRun", true}, {"folder", *folder},
                                     {"total", items.size()}, {"willRename", renames.size()}, {"changes", changes}});

    const auto& root = store.paths().source_root;
    if (!renames.empty()) {
        const auto dir = safe_under(root, *folder);
        std::unordered_set<std::string> moving_names;
        const auto name_key = [](std::string name) {
#ifdef _WIN32
            return core::to_lower_ascii(std::move(name));
#else
            return name;
#endif
        };
        for (auto& rename : renames) {
            rename.source = safe_under(root, rename.item->path);
            rename.target = dir / path_from_utf8(rename.name);
            rename.temporary = dir / path_from_utf8(".ren-" + crypto::random_hex(8) +
                                                    utf8_path(rename.target.extension()));
            moving_names.insert(name_key(utf8_path(rename.source.filename())));
        }
        for (const auto& rename : renames) {
            if (fs::exists(fs::symlink_status(rename.target)) && !moving_names.contains(name_key(rename.name)))
                return fail(resp, 409, "目标文件名已存在：" + rename.name);
        }

        size_t staged = 0, finalized = 0;
        try {
            for (const auto& rename : renames) {
                if (!fs::is_regular_file(rename.source)) throw std::runtime_error("源文件不存在");
                move_without_overwrite(rename.source, rename.temporary);
                ++staged;
            }
            for (const auto& rename : renames) {
                move_without_overwrite(rename.temporary, rename.target);
                ++finalized;
            }
        } catch (const std::exception& ex) {
            std::cerr << "normalize_folder_names: " << ex.what() << '\n';
            bool rollback_failed = false;
            for (size_t i = 0; i < finalized; ++i) {
                auto& rename = renames[i];
                try {
                    move_without_overwrite(rename.target, rename.temporary);
                } catch (const std::exception& rollback_error) {
                    std::cerr << "normalize_folder_names rollback: " << rollback_error.what() << '\n';
                    rename.item->path = utf8_path(rename.target.lexically_relative(root));
                    rename.temporary.clear();
                    rollback_failed = true;
                }
            }
            while (staged > 0) {
                auto& rename = renames[--staged];
                if (rename.temporary.empty()) continue;
                try {
                    move_without_overwrite(rename.temporary, rename.source);
                } catch (const std::exception& rollback_error) {
                    std::cerr << "normalize_folder_names rollback: " << rollback_error.what() << '\n';
                    rename.item->path = utf8_path(rename.temporary.lexically_relative(root));
                    rollback_failed = true;
                }
            }
            if (rollback_failed) library_changed(store);
            return fail(resp, 500, rollback_failed ? "重命名失败，部分文件无法恢复原名" : "重命名失败，已恢复原名");
        }

        std::vector<json> logs;
        logs.reserve(renames.size());
        const auto now = core::now_utc_iso();
        for (const auto& rename : renames) {
            auto& item = *rename.item;
            const auto from = std::exchange(item.path, utf8_path(rename.target.lexically_relative(root)));
            logs.push_back({{"id", item.id}, {"from", from}, {"to", item.path}, {"fromFolder", item.folder},
                            {"toFolder", item.folder}, {"fileName", rename.name}, {"renamed", true},
                            {"tagsBefore", item.tags}, {"tagsAfter", item.tags}, {"atUtc", now}, {"error", nullptr}});
        }
        library_changed(store);
        store.append_move_logs_locked(logs);
    }
    return reply_json(resp, {{"ok", true}, {"dryRun", false}, {"folder", *folder}, {"total", items.size()},
                        {"renamed", renames.size()}, {"changes", changes}});
}

bool rename_merge_folders(Store& store, Response& resp, const json& body) {
    const auto from = normalize_target_folder(string_field(body, "from"));
    const auto to = normalize_target_folder(string_field(body, "to"));
    if (!from || from->empty() || !to || to->empty() || core::to_lower_ascii(*from) == core::to_lower_ascii(*to))
        return fail(resp, 400, "源目录和目标目录必须合法且不同");
    if (core::to_lower_ascii(*to).starts_with(core::to_lower_ascii(*from) + "/"))
        return fail(resp, 400, "不能将目录合并到自身的子目录中");

    const auto from_low = core::to_lower_ascii(*from);
    const auto prefix_low = from_low + "/";
    const auto matches = [&](const std::string& folder) {
        const auto cur = core::to_lower_ascii(folder);
        return cur == from_low || cur.starts_with(prefix_low);
    };
    const auto target_for = [&](const std::string& folder) {
        if (core::to_lower_ascii(folder) == from_low) return *to;
        return normalize_target_folder(*to + "/" + folder.substr(prefix_low.size())).value_or(*to);
    };
    std::vector<ImageItem*> matched;
    for (auto& item : store.images_) {
        if (matches(item.folder) || std::any_of(item.extra_folders.begin(), item.extra_folders.end(), matches))
            matched.push_back(&item);
    }
    if (is_dry_run(body)) return reply_json(resp, {{"ok", true}, {"dryRun", true}, {"from", *from}, {"to", *to},
                                             {"count", matched.size()}});

    size_t moved = 0, failed = 0;
    bool extras_changed = false;
    std::vector<json> logs;
    std::set<fs::path, std::greater<>> source_dirs;
    for (auto* item : matched) {
        if (matches(item->folder)) {
            const auto target = target_for(item->folder);
            json log;
            std::string error;
            if (move_image_locked(store, *item, target, {}, log, error)) {
                ++moved;
                auto dir = path_from_utf8(log["from"].get<std::string>()).parent_path();
                for (; matches(utf8_path(dir)); dir = dir.parent_path()) source_dirs.insert(dir);
            } else {
                ++failed;
            }
            logs.push_back(std::move(log));
        }
        auto extras = item->extra_folders;
        for (auto& folder : extras) {
            if (matches(folder)) folder = target_for(folder);
        }
        extras = unique_extra_folders(std::move(extras), item->folder);
        if (extras != item->extra_folders) {
            item->extra_folders = std::move(extras);
            extras_changed = true;
        }
    }
    for (const auto& dir : source_dirs) {
        const auto path = store.paths().source_root / dir;
        std::error_code ignored;
        if (fs::is_directory(fs::symlink_status(path, ignored))) fs::remove(path, ignored);
    }
    if (moved > 0 || extras_changed) library_changed(store);
    // 目录重命名/合并时迁移已有加密锁路径（ASCII 忽略大小写），合并冲突时优先保留目标目录原有密码。
    bool locks_changed = false;
    const auto from_l = core::to_lower_ascii(*from);
    const auto from_prefix_l = from_l + "/";
    const auto matches_lock = [&](const std::string& folder) {
        const auto fl = core::to_lower_ascii(folder);
        return fl == from_l || fl.starts_with(from_prefix_l);
    };
    std::vector<core::FolderLock> next_locks;
    std::vector<core::FolderLock> migrated_locks;
    std::unordered_set<std::string> seen_lock_keys;
    for (auto& lock : store.folder_locks_) {
        if (matches_lock(lock.folder)) {
            const auto fl = core::to_lower_ascii(lock.folder);
            lock.folder = (fl == from_l)
                ? *to
                : normalize_target_folder(*to + "/" + lock.folder.substr(from_prefix_l.size())).value_or(*to);
            migrated_locks.push_back(std::move(lock));
            locks_changed = true;
        } else if (seen_lock_keys.insert(core::to_lower_ascii(lock.folder)).second) {
            next_locks.push_back(std::move(lock));
        } else {
            locks_changed = true;
        }
    }
    for (auto& lock : migrated_locks) {
        if (seen_lock_keys.insert(core::to_lower_ascii(lock.folder)).second) {
            next_locks.push_back(std::move(lock));
        }
    }
    bool series_changed = false;
    std::vector<std::string> next_series;
    std::unordered_set<std::string> seen_series;
    for (auto sf : store.series_folders_) {
        if (matches_lock(sf)) {
            const auto fl = core::to_lower_ascii(sf);
            sf = (fl == from_l)
                ? *to
                : normalize_target_folder(*to + "/" + sf.substr(from_prefix_l.size())).value_or(*to);
            series_changed = true;
        }
        if (seen_series.insert(core::to_lower_ascii(sf)).second) next_series.push_back(std::move(sf));
        else series_changed = true;
    }
    if (locks_changed || series_changed) {
        if (locks_changed) store.folder_locks_ = std::move(next_locks);
        if (series_changed) store.series_folders_ = std::move(next_series);
        store.save_index_options_locked();
    }
    if (!logs.empty()) store.append_move_logs_locked(logs);
    return reply_json(resp, {{"ok", failed == 0}, {"dryRun", false}, {"from", *from}, {"to", *to},
                        {"moved", moved}, {"failed", failed}});
}

bool organize_folders_by_work(Store& store, Response& resp, const json& body) {
    if (store.tag_vocab_corrupt()) return fail(resp, 500, "标签词典已损坏");

    const bool dry_run = is_dry_run(body);
    auto source = sakura::util::trim(string_field(body, "sourceFolder"));
    std::replace(source.begin(), source.end(), '\\', '/');
    const auto prefix = source + "/";
    const auto excluded_ids = strings(body, "excludeIds", store.images_.size());
    const std::unordered_set<std::string> excluded(excluded_ids.begin(), excluded_ids.end());
    const auto overrides_field = body.find("overrides");
    const auto* overrides = overrides_field != body.end() && overrides_field->is_object() ? &*overrides_field : nullptr;

    std::unordered_map<std::string, size_t> folder_counts;
    for (const auto& item : store.images_) {
        if (!item.folder.empty()) ++folder_counts[core::to_lower_ascii(item.folder.substr(0, item.folder.find('/')))];
    }
    std::unordered_map<std::string, std::string> work_keys;
    for (const auto& entry : store.tag_vocab_) {
        if (entry.category == "work") work_keys.emplace(core::to_lower_ascii(entry.key), entry.key);
    }
    const auto count_in_folder = [&](const std::string& key) -> size_t {
        const auto count = folder_counts.find(key);
        return count == folder_counts.end() ? 0 : count->second;
    };

    struct Group {
        std::string target;
        size_t count = 0;
        size_t multi_work_count = 0;
        std::vector<std::string> sample_ids;
    };
    std::vector<Group> groups;
    std::unordered_map<std::string, size_t> group_indices;
    json unmatched_sample = json::array();
    size_t scanned = 0, planned = 0, multi_work = 0, unmatched = 0, already_in_place = 0;
    size_t moved = 0, extra_indexed = 0, failed = 0, skipped = 0;
    std::vector<json> logs;
    for (auto& item : store.images_) {
        if (!source.empty() && item.folder != source && !item.folder.starts_with(prefix)) continue;
        ++scanned;
        if (excluded.contains(item.id)) {
            ++skipped;
            continue;
        }

        std::unordered_set<std::string> work_set;
        for (const auto& tag : item.tags) {
            auto key = core::to_lower_ascii(tag);
            if (work_keys.contains(key)) work_set.insert(std::move(key));
        }
        if (work_set.size() > 1) work_set.erase("原创");
        std::vector<std::string> works(work_set.begin(), work_set.end());
        std::sort(works.begin(), works.end(), [&](const auto& a, const auto& b) {
            const auto a_count = count_in_folder(a), b_count = count_in_folder(b);
            return a_count == b_count ? a < b : a_count > b_count;
        });

        std::vector<std::string> work_folders;
        for (const auto& key : works) {
            auto folder = normalize_target_folder(work_keys.at(key));
            if (folder && !folder->empty() && folder->find('/') == std::string::npos)
                work_folders.push_back(std::move(*folder));
        }
        std::string target = work_folders.empty() ? std::string{} : work_folders.front();
        if (overrides) {
            auto folder = normalize_target_folder(string_field(*overrides, item.id.c_str()));
            if (folder && !folder->empty()) target = std::move(*folder);
        }
        if (target.empty()) {
            ++unmatched;
            ++skipped;
            if (dry_run && unmatched_sample.size() < 30)
                unmatched_sample.push_back({{"id", item.id}, {"name", item.file_name()},
                                            {"folder", item.folder}, {"tags", item.tags}});
            continue;
        }

        const bool needs_move = item.folder != target;
        auto extras = unique_extra_folders(item.extra_folders, target);
        const auto existing_extra_count = extras.size();
        extras.insert(extras.end(), work_folders.begin(), work_folders.end());
        extras = unique_extra_folders(std::move(extras), target);
        const bool adds_extras = extras.size() > existing_extra_count;
        if (!needs_move && !adds_extras) {
            ++already_in_place;
            ++skipped;
            continue;
        }

        if (dry_run) {
            const bool multiple = works.size() > 1;
            ++planned;
            multi_work += multiple;
            const auto [index, inserted] = group_indices.try_emplace(target, groups.size());
            if (inserted) groups.push_back({target, 0, 0, {}});
            auto& group = groups[index->second];
            ++group.count;
            group.multi_work_count += multiple;
            if (group.sample_ids.size() < 5) group.sample_ids.push_back(item.id);
            continue;
        }

        if (needs_move) {
            json log;
            std::string error;
            const bool ok = move_image_locked(store, item, target, {}, log, error);
            logs.push_back(std::move(log));
            if (!ok) {
                ++failed;
                continue;
            }
            ++moved;
        }
        if (adds_extras) {
            item.extra_folders = std::move(extras);
            ++extra_indexed;
        }
    }

    if (dry_run) {
        std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) {
            return a.count == b.count ? a.target < b.target : a.count > b.count;
        });
        json summary = json::array();
        for (const auto& group : groups) {
            summary.push_back({{"targetFolder", group.target}, {"count", group.count},
                               {"multiWorkCount", group.multi_work_count}, {"sampleIds", group.sample_ids}});
        }
        return reply_json(resp, {{"ok", true}, {"dryRun", true}, {"totalScanned", scanned}, {"plannedCount", planned},
                            {"multiWorkCount", multi_work}, {"unmatchedCount", unmatched},
                            {"alreadyInPlace", already_in_place},
                            {"groups", summary}, {"unmatchedSample", unmatched_sample}});
    }
    if (moved > 0 || extra_indexed > 0) library_changed(store);
    if (!logs.empty()) store.append_move_logs_locked(logs);
    return reply_json(resp, {{"ok", failed == 0}, {"dryRun", false}, {"moved", moved},
                        {"extraIndexed", extra_indexed}, {"failed", failed}, {"skipped", skipped}});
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

    // 锁外完成文件名校验、临时文件落盘、压缩优化与哈希探测，避免重 CPU/I/O 长期占用全局写锁。
    struct StagedUpload {
        std::string name;
        std::optional<TemporaryFile> file;
        PreparedUpload prepared;
        std::string error;
    };
    std::vector<StagedUpload> staged_uploads;
    staged_uploads.reserve(files.size());
    for (const auto& file : files) {
        StagedUpload item;
        item.name = normalized_filename(file.filename);
        if (!safe_segment(item.name) || !img::is_supported_image_ext(item.name)) {
            item.error = "文件名或图片格式不支持";
        } else {
            try {
                const auto ext = core::to_lower_ascii(utf8_path(path_from_utf8(item.name).extension()));
                TemporaryFile temp{store.paths().data_dir / (".upload-" + crypto::random_hex(12) + ext)};
                write_upload(temp.path, file.data);
                item.prepared = prepare_staged_upload(temp.path, *folder, file.filename);
                if (!item.prepared.error.empty()) item.error = item.prepared.error;
                item.file.emplace(std::move(temp));
            } catch (const std::exception& ex) {
                item.error = ex.what();
            }
        }
        staged_uploads.push_back(std::move(item));
    }

    int added = 0, skipped = 0, failed = 0;
    json results = json::array();
    {
        std::unique_lock lock(store.mutex());
        if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
        for (auto& staged : staged_uploads) {
            json result = {{"name", staged.name}, {"ok", false}, {"skipped", false},
                           {"id", nullptr}, {"savedAs", nullptr}, {"relativePath", nullptr}, {"error", nullptr}};
            if (!staged.file || !staged.error.empty()) {
                ++failed;
                result["error"] = staged.error;
                results.push_back(result);
                continue;
            }
            bool duplicate = false;
            std::string error;
            auto item = commit_prepared_upload_locked(store, staged.prepared, tags, overwrite, duplicate, error, true);
            if (!item) {
                ++failed;
                result["error"] = error;
            } else {
                result.update({{"ok", true}, {"skipped", duplicate}, {"id", item->id},
                               {"savedAs", item->file_name()}, {"relativePath", item->path}});
                if (duplicate) ++skipped;
                else ++added;
            }
            results.push_back(result);
        }
        if (added > 0) {
            library_changed(store);
            store.prune_orphan_likes_locked();
        }
    }
    return reply_json(resp, {{"ok", failed == 0}, {"added", added}, {"skipped", skipped}, {"failed", failed},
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

    const auto outcomes = trash_images_batch_locked(store, paths, true);
    int deleted = 0, failed = 0;
    json files = json::array();
    for (const auto& item : outcomes) {
        if (item.ok) ++deleted;
        else ++failed;
        files.push_back({{"path", item.path}, {"ok", item.ok},
                         {"error", item.ok ? json(nullptr) : json(item.error)}});
    }
    return reply_json(resp, {{"ok", failed == 0}, {"deleted", deleted}, {"failed", failed},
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
        return reply_json(resp, {{"count", entries.size()}, {"bytes", bytes},
                            {"dir", utf8_path(store.paths().trash_dir)}, {"entries", entries}});
    }
    if (operation == "empty") {
        uintmax_t bytes = 0;
        int removed = 0;
        json remaining = json::array();
        json failures = json::array();
        for (const auto& entry : entries) {
            std::error_code error;
            const auto name = string_field(entry, "trashName");
            auto path = store.paths().trash_dir / path_from_utf8(name);
            auto size = fs::file_size(path, error);
            if (!error && fs::remove(path, error)) {
                bytes += size;
                ++removed;
            } else {
                const std::string err_msg = error ? error.message() : "无法删除回收站文件";
                sakura::util::log_error("trash-empty", name + ": " + err_msg);
                failures.push_back({{"trashName", name}, {"error", err_msg}});
                remaining.push_back(entry);
            }
        }
        save_trash(store, remaining);
        return reply_json(resp, {{"ok", remaining.empty()}, {"removed", removed}, {"bytes", bytes},
                                 {"failed", remaining.size()}, {"failures", failures}});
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
            if (store.id_to_idx_.contains(item.id)) {
                details.push_back({{"name", name}, {"ok", false}, {"error", "图库中已存在相同内容图片"}});
                continue;
            }
            set_path(item, store, destination);
            item.tags = store.folder_tags_for_locked(item.folder);
            for (const auto& tag : strings(*entry, "tags")) add_tag(item.tags, store.canonicalize_tag_locked(tag));
            std::sort(item.tags.begin(), item.tags.end(), [](const auto& a, const auto& b) {
                return core::to_lower_ascii(a) < core::to_lower_ascii(b);
            });
            if (auto it = entry->find("visible"); it != entry->end() && it->is_boolean()) item.visible = it->get<bool>();
            auto added = string_field(*entry, "addedUtc");
            if (!added.empty()) item.added_utc = added;
            item.source_url = string_field(*entry, "sourceUrl");
            item.pixiv_id = string_field(*entry, "pixivId");
            item.danbooru_id = string_field(*entry, "danbooruId");
            item.artist = string_field(*entry, "artist");
            item.autotag_checked_utc = string_field(*entry, "autotagCheckedUtc");
            item.extra_folders = unique_extra_folders(strings(*entry, "extraFolders"), item.folder);
            fs::create_directories(destination.parent_path());
            move_without_overwrite(source, destination);
            store.images_.push_back(item);
            store.id_to_idx_[item.id] = store.images_.size() - 1;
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
    return reply_json(resp, {{"ok", restored > 0}, {"restored", restored}, {"failed", names.size() - restored}, {"details", details}});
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
    const bool dry_run = is_dry_run(body);
    EmptySweep sweep{store.paths().source_root, dry_run, {}, {}, {}, {}, {}};
    for (const auto& name : store.exclude_folders_) sweep.exclude.insert(core::to_lower_ascii(sakura::util::trim(name)));
    if (fs::exists(sweep.root)) {
        for (const auto& child : fs::directory_iterator(sweep.root)) {
            if (fs::is_directory(child.symlink_status())) sweep.visit(child.path());
        }
    }
    return reply_json(resp, {{"ok", true}, {"dryRun", dry_run}, {"removedFolders", sweep.removed},
                        {"removedJunkFiles", sweep.junk}, {"protectedFolders", sweep.protected_dirs},
                        {"failed", sweep.failed}});
}

bool backgrounds(Store& store, const Request& req, Response& resp) {
    if (req.method == "DELETE") {
        std::unique_lock lock(store.mutex());
        auto id = req.path.substr(std::string("/api/admin/backgrounds/").size());
        auto bg = std::find_if(store.backgrounds_.begin(), store.backgrounds_.end(), [&](const auto& b) { return b.id == id; });
        if (bg == store.backgrounds_.end()) return fail(resp, 404, "背景图不存在");
        auto file = safe_under(store.paths().bg_dir, bg->file_name);
        // 先更新清单并落盘，再删原文件与派生缩略图，防止落盘失败造成悬空引用。
        const auto removed_bg = *bg;
        const auto removed_idx = static_cast<std::ptrdiff_t>(bg - store.backgrounds_.begin());
        store.backgrounds_.erase(bg);
        try {
            store.save_backgrounds_locked();
        } catch (...) {
            store.backgrounds_.insert(store.backgrounds_.begin() + removed_idx, removed_bg);
            throw;
        }
        if (store.settings_.background_id == id) {
            store.settings_.background_id.clear();
            store.save_settings_locked();
        }
        std::error_code ec;
        if (fs::is_regular_file(fs::symlink_status(file, ec))) fs::remove(file, ec);
        const fs::path bg_thumb_dir = store.paths().thumbs_dir / "_bg";
        if (fs::is_directory(bg_thumb_dir, ec)) {
            const std::string prefix = id + "_";
            for (const auto& child : fs::directory_iterator(bg_thumb_dir, ec)) {
                if (utf8_path(child.path().filename()).starts_with(prefix)) {
                    std::error_code rm_ec;
                    fs::remove(child.path(), rm_ec);
                }
            }
        }
        return reply_json(resp, {{"ok", true}});
    }

    // 锁外完成 multipart 解析、落盘与图片探测，仅在提交元数据时短持写锁。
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

    std::unique_lock lock(store.mutex());
    move_without_overwrite(temp.path, store.paths().bg_dir / bg.file_name);
    store.backgrounds_.push_back(bg);
    store.save_backgrounds_locked();
    if (store.settings_.background_id.empty()) {
        store.settings_.background_id = bg.id;
        store.save_settings_locked();
    }
    return reply_json(resp, {{"ok", true}, {"id", bg.id}, {"url", "/bg/" + bg.id + "/1600.jpg"},
                        {"w", info.width}, {"h", info.height}});
}

bool reconcile(Store& store, Response& resp) {
    struct IndexedSnapshot {
        std::string id;
        std::string path;
        std::string name;
        int64_t size = 0;
        int width = 0;
        int height = 0;
    };
    const auto& root = store.paths().source_root;
    std::unordered_set<std::string> excludes{"data", "thumbs", "logs"};
    std::unordered_set<std::string> indexed;
    std::unordered_map<std::string, IndexedSnapshot> by_id;
    json broken = json::array();
    size_t broken_count = 0;
    {
        // 仅在拷贝索引快照时持读锁，后续递归扫盘与 SHA-256 全部在锁外执行。
        std::shared_lock lock(store.mutex());
        for (const auto& folder : store.exclude_folders_) excludes.insert(core::to_lower_ascii(sakura::util::trim(folder)));
        indexed.reserve(store.images_.size());
        by_id.reserve(store.images_.size());
        for (const auto& item : store.images_) {
            indexed.insert(item.path);
            const auto name = item.file_name();
            by_id.emplace(item.id, IndexedSnapshot{item.id, item.path, name, item.size, item.width, item.height});
            if ((item.width <= 0 || item.height <= 0) && ++broken_count <= 200)
                broken.push_back({{"id", item.id}, {"path", item.path}, {"name", name},
                                  {"folder", item.folder}, {"size", item.size}, {"w", item.width},
                                  {"h", item.height}, {"thumb", "/img/" + item.id + "/480.jpg"}});
        }
    }
    std::unordered_set<std::string> disk;
    int skipped_folders = 0;
    json skipped_folder_details = json::array();
    if (fs::exists(root)) {
        std::error_code walk_ec;
        for (auto it = fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied, walk_ec);
             !walk_ec && it != fs::recursive_directory_iterator(); ) {
            std::error_code st_ec;
            auto status = it->symlink_status(st_ec);
            if (st_ec) {
                ++skipped_folders;
                if (skipped_folder_details.size() < 50) {
                    skipped_folder_details.push_back({{"path", utf8_path(it->path().lexically_relative(root))},
                                                      {"error", st_ec.message()}});
                }
                it.disable_recursion_pending();
            } else if (fs::is_directory(status)) {
                const auto rel = utf8_path(it->path().lexically_relative(root));
                if (excludes.contains(core::to_lower_ascii(utf8_path(it->path().filename())))) {
                    it.disable_recursion_pending();
                    ++skipped_folders;
                } else {
                    std::error_code probe_ec;
                    (void)fs::directory_iterator(it->path(), probe_ec);
                    if (probe_ec) {
                        ++skipped_folders;
                        if (skipped_folder_details.size() < 50) {
                            skipped_folder_details.push_back({{"path", rel}, {"error", probe_ec.message()}});
                        }
                        sakura::util::log_error("reconcile", "skip unreadable folder " + rel + ": " + probe_ec.message());
                        it.disable_recursion_pending();
                    }
                }
            } else if (fs::is_regular_file(status) && img::is_supported_image_ext(utf8_path(it->path()))) {
                disk.insert(utf8_path(it->path().lexically_relative(root)));
            }
            it.increment(walk_ec);
            if (walk_ec) {
                ++skipped_folders;
                if (skipped_folder_details.size() < 50) {
                    skipped_folder_details.push_back({{"path", ""}, {"error", walk_ec.message()}});
                }
                sakura::util::log_error("reconcile", std::string("directory walk error: ") + walk_ec.message());
                break;
            }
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
        const auto file = root / path_from_utf8(path);
        auto id = crypto::sha256_file_prefix16_hex(utf8_path(file));
        auto twin = by_id.find(id);
        if (!id.empty() && twin != by_id.end()) {
            if (++duplicate_count <= 200) {
                const auto& item = twin->second;
                std::error_code error;
                const auto disk_size = fs::file_size(file, error);
                duplicates.push_back({{"diskPath", path}, {"sameContentAs", item.path}, {"diskSize", error ? 0 : disk_size},
                    {"indexedId", item.id}, {"indexedName", item.name}, {"indexedSize", item.size},
                    {"indexedW", item.width}, {"indexedH", item.height}, {"indexedThumb", "/img/" + item.id + "/480.jpg"}});
            }
        } else {
            if (++new_count <= 200) unindexed.push_back({{"diskPath", path}, {"reason", "未索引的新文件"}});
        }
    }
    const bool aligned = missing_count == 0 && new_count == 0;
    const bool healthy = aligned && broken_count == 0;
    std::string hint = aligned ? "索引与磁盘一致" : "索引与磁盘有差异，点「重新索引」对齐";
    if (broken_count > 0) hint += "，发现 " + std::to_string(broken_count) + " 张破损图";
    return reply_json(resp, {{"indexedCount", indexed.size()}, {"diskCount", disk.size()},
        {"missingOnDiskCount", missing_count}, {"notIndexedCount", extra_count}, {"duplicateCount", duplicate_count},
        {"unindexedCount", new_count}, {"missingOnDisk", missing}, {"notIndexed", not_indexed}, {"duplicates", duplicates},
        {"brokenImagesCount", broken_count}, {"brokenImages", broken},
        {"unindexed", unindexed}, {"skippedFolders", skipped_folders},
        {"skippedFolderDetails", skipped_folder_details}, {"healthy", healthy}, {"hint", hint}});
}

bool delete_disk_duplicates(Store& store, Response& resp, const json& body) {
    const auto paths = strings(body, "paths", 500);
    if (paths.empty()) return fail(resp, 400, "没有指定要清理的重复图片");
    const auto& root = store.paths().source_root;
    std::unordered_set<std::string> indexed, seen;
    for (const auto& item : store.images_) indexed.insert(item.path);
    std::vector<std::string> validated;
    json results = json::array();
    size_t deleted = 0, failed = 0;
    for (auto path : paths) {
        std::replace(path.begin(), path.end(), '\\', '/');
        try {
            const auto source = safe_under(root, path);
            path = utf8_path(source.lexically_relative(root));
            if (!seen.insert(path).second) continue;
            if (indexed.contains(path)) throw std::runtime_error("不能清理已索引的图片");
            if (!fs::is_regular_file(source) || !img::is_supported_image_ext(path))
                throw std::runtime_error("图片文件不存在或格式不受支持");
            const auto id = crypto::sha256_file_prefix16_hex(utf8_path(source));
            const auto twin = store.id_to_idx_.find(id);
            if (id.empty() || twin == store.id_to_idx_.end())
                throw std::runtime_error("未找到同内容的已索引图片");
            const auto indexed_file = safe_under(root, store.images_[twin->second].path);
            if (!fs::is_regular_file(fs::symlink_status(indexed_file)))
                throw std::runtime_error("已索引原图在磁盘上不存在，拒绝清理该副本");
            std::error_code eq_error;
            if (fs::equivalent(source, indexed_file, eq_error) && !eq_error)
                throw std::runtime_error("不能清理已索引的图片");
            validated.push_back(std::move(path));
        } catch (const std::exception& ex) {
            ++failed;
            results.push_back({{"path", path}, {"ok", false}, {"error", ex.what()}});
        }
    }
    for (const auto& outcome : trash_images_batch_locked(store, validated, false)) {
        if (outcome.ok) ++deleted;
        else ++failed;
        results.push_back({{"path", outcome.path}, {"ok", outcome.ok},
                           {"error", outcome.ok ? json(nullptr) : json(outcome.error)}});
    }
    return reply_json(resp, {{"ok", failed == 0}, {"deleted", deleted}, {"failed", failed}, {"results", results}});
}

bool merge_similar_images(Store& store, Response& resp, const json& body) {
    const auto keep_id = string_field(body, "keepId");
    const auto drop_ids = strings(body, "dropIds", 100);
    auto* keep = store.find_image_locked(keep_id);
    if (!keep) return fail(resp, 400, "要保留的图片不在索引中");
    if (drop_ids.empty() || std::find(drop_ids.begin(), drop_ids.end(), keep_id) != drop_ids.end())
        return fail(resp, 400, "请选择要合并的其他图片");
    if (store.tag_vocab_corrupt() || store.tag_batches_corrupt())
        return fail(resp, 500, "标签词库或标签批次记录损坏");

    std::vector<std::pair<std::string, std::string>> drops;
    std::unordered_set<std::string> drop_set;
    std::vector<std::string> add_tags;
    auto extra_folders = keep->extra_folders;
    core::ImageSourceUpdate source{keep, {}, {}, {}, {}};
    for (const auto& id : drop_ids) {
        const auto* drop = store.find_image_locked(id);
        if (!drop) continue;
        drops.emplace_back(id, drop->path);
        drop_set.insert(id);
        add_tags.insert(add_tags.end(), drop->tags.begin(), drop->tags.end());
        extra_folders.insert(extra_folders.end(), drop->extra_folders.begin(), drop->extra_folders.end());
        if (keep->source_url.empty() && source.source_url.empty()) source.source_url = drop->source_url;
        if (keep->pixiv_id.empty() && source.pixiv_id.empty()) source.pixiv_id = drop->pixiv_id;
        if (keep->danbooru_id.empty() && source.danbooru_id.empty()) source.danbooru_id = drop->danbooru_id;
        if (keep->artist.empty() && source.artist.empty()) source.artist = drop->artist;
    }

    std::string batch_id;
    if (!drops.empty()) {
        auto update = store.build_tag_update_locked(*keep, {std::move(add_tags), {}, {}}, true);
        extra_folders = unique_extra_folders(std::move(extra_folders), keep->folder);
        core::TagWrite write;
        write.bump_revision = update.changed() || extra_folders != keep->extra_folders;
        if (!update.delta.added.empty()) {
            core::TagBatchRecord batch;
            batch.batch_id = batch_id = crypto::random_hex(16);
            batch.created_utc = core::now_utc_iso();
            batch.source = "dedup-merge";
            batch.note = "合并近似重复图保留 " + keep_id;
            batch.items.push_back(std::move(update.delta));
            write.batches.emplace(store.tag_batches_).push_back(std::move(batch));
        }
        if (update.changed()) write.images.push_back(std::move(update));
        if (!source.source_url.empty() || !source.pixiv_id.empty() || !source.danbooru_id.empty() || !source.artist.empty())
            write.sources.push_back(std::move(source));
        const auto prev_extra_folders = keep->extra_folders;
        keep->extra_folders = std::move(extra_folders);
        try {
            store.commit_tag_write_locked(std::move(write));
        } catch (...) {
            keep->extra_folders = prev_extra_folders;
            throw;
        }
    }

    std::vector<std::string> drop_paths;
    drop_paths.reserve(drops.size());
    for (const auto& [_, path] : drops) drop_paths.push_back(path);
    json removed = json::array(), errors = json::array();
    std::unordered_set<std::string> actually_removed_ids;
    // 禁用 trash_images_batch_locked 内即时清孤儿赞，先迁移合并项的点赞再统一清理。
    for (const auto& outcome : trash_images_batch_locked(store, drop_paths, true, false)) {
        if (outcome.ok) {
            actually_removed_ids.insert(outcome.id);
            removed.push_back(outcome.id);
        } else {
            errors.push_back({{"id", outcome.id}, {"path", outcome.path}, {"error", outcome.error}});
        }
    }
    if (!actually_removed_ids.empty()) {
        bool users_changed = false;
        for (auto& user : store.users_) {
            bool likes_changed = false;
            for (auto& id : user.liked_ids) {
                if (!actually_removed_ids.contains(id)) continue;
                id = keep_id;
                likes_changed = true;
            }
            if (!likes_changed) continue;
            std::unordered_set<std::string> seen;
            std::erase_if(user.liked_ids, [&](const auto& id) { return !seen.insert(id).second; });
            users_changed = true;
        }
        if (users_changed) store.save_users_locked(true);
    }
    store.prune_orphan_likes_locked();
    return reply_json(resp, {{"ok", errors.empty()}, {"keepId", keep_id}, {"mergedCount", drops.size()},
                        {"deleted", removed.size()}, {"failed", errors.size()}, {"batchId", batch_id},
                        {"removedIds", removed}, {"errors", errors}});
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
    if (!is_direct_loopback(req))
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
        return reply_json(resp, {{"running", running}, {"finished", finished}, {"exitCode", exit_code},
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
        return reply_json(resp, {{"ok", code == 0}, {"output", tail_lines(temp.path, 40)}}, code == 0 ? 200 : 500);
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
    return reply_json(resp, {{"ok", true}, {"group", group}, {"logPath", utf8_path(log_path)},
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
            body = parse_json_body(req);
        }
        if (route.starts_with("users/")) return users(store, req, resp, body);
        if ((post && route == "local-sync") || (get && (route == "local-sync/preview" || route == "local-sync/status")))
            return local_sync(store, req, resp, body);
        if (get && route == "reconcile/similar") return reply_json(resp, store.phash_status());
        if (post && route == "reconcile/similar/scan") {
            if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
            const auto distance = body.find("maxDistance");
            const int max_distance = distance != body.end() && distance->is_number_integer() ? distance->get<int>() : 8;
            const bool started = store.start_phash_scan_async(max_distance);
            return reply_json(resp, {{"ok", true}, {"started", started}, {"status", store.phash_status()}});
        }
        if (get && route == "reconcile") return reconcile(store, resp);
        if (get && route == "trash") {
            std::shared_lock lock(store.mutex());
            return trash(store, resp, "list", body);
        }
        if ((post && route == "backgrounds") || (req.method == "DELETE" && route.starts_with("backgrounds/"))) {
            return backgrounds(store, req, resp);
        }
        if (post && route == "images/upload") return upload_images(store, req, resp);
        if (post && route == "folders/lock") {
            std::string pre_hash, pre_salt;
            const bool enabling = body.contains("enabled") && body["enabled"].is_boolean() ? body["enabled"].get<bool>() : true;
            const auto password = string_field(body, "password");
            if (enabling && !password.empty()) {
                if (sakura::util::utf8_codepoints(password) < 4 || password.size() > 128)
                    return fail(resp, 400, "目录密码长度需在 4 到 128 个字符之间");
                auto [h, s] = crypto::hash_password(password);
                pre_hash = std::move(h);
                pre_salt = std::move(s);
            }
            std::unique_lock lock(store.mutex());
            if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
            return set_folder_lock(store, resp, body, pre_hash, pre_salt);
        }
        if (!post || (route != "images/delete" && route != "images/move" &&
            route != "trash/restore" && route != "trash/empty" && route != "folders/clean-empty" &&
            route != "folders/rename-merge" && route != "folders/organize-by-work" && route != "folders/series" &&
            route != "folders/normalize-names" && route != "reconcile/delete-disk-duplicates" &&
            route != "reconcile/similar/merge")) return false;
        std::unique_lock lock(store.mutex());
        if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
        if (route == "images/delete") return delete_images(store, resp, body);
        if (route == "images/move") return move_images(store, resp, body);
        if (route == "folders/clean-empty") return clean_empty(store, resp, body);
        if (route == "folders/rename-merge") return rename_merge_folders(store, resp, body);
        if (route == "folders/organize-by-work") return organize_folders_by_work(store, resp, body);
        if (route == "folders/series") return mark_series_folder(store, resp, body);
        if (route == "folders/normalize-names") return normalize_folder_names(store, resp, body);
        if (route == "reconcile/delete-disk-duplicates") return delete_disk_duplicates(store, resp, body);
        if (route == "reconcile/similar/merge") return merge_similar_images(store, resp, body);
        return trash(store, resp, route == "trash/restore" ? "restore" : "empty", body);
    } catch (const json::exception&) {
        throw;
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
