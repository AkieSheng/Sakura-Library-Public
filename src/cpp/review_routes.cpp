#include "paths.hpp"
#include "review_routes.hpp"

#include "admin_routes.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"
#include "util.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

namespace sakura::api {
namespace {

namespace fs = std::filesystem;
using core::json;
using Tags = std::vector<std::string>;

constexpr size_t max_upload_bytes = 64 * 1024 * 1024;

bool reply(http::Response& resp, const json& value) {
    resp.json(200, value.dump());
    resp.set_header("Cache-Control", "no-store");
    return true;
}

bool reject(http::Response& resp, int status, const std::string& error) {
    resp.json(status, json{{"error", error}}.dump());
    resp.set_header("Cache-Control", "no-store");
    return true;
}

const json& field(const json& obj, const char* key) {
    static const json kNull;
    const auto item = obj.find(key);
    return item == obj.end() ? kNull : *item;
}

std::string string_field(const json& obj, const char* key) {
    const auto item = obj.find(key);
    return item != obj.end() && item->is_string() ? item->get<std::string>() : "";
}

bool contains_tag(const Tags& tags, const std::string& tag) {
    const auto key = core::to_lower_ascii(tag);
    return std::ranges::any_of(tags, [&](const auto& current) {
        return core::to_lower_ascii(current) == key;
    });
}

Tags clean_tags(const json& raw) {
    Tags tags;
    if (!raw.is_array()) return tags;
    for (const auto& item : raw) {
        if (!item.is_string()) continue;
        std::istringstream words(item.get<std::string>());
        std::string tag, word;
        while (words >> word) {
            if (!tag.empty()) tag += ' ';
            tag += word;
        }
        size_t chars = 0;
        for (size_t i = 0; i < tag.size(); ++i) {
            if ((static_cast<unsigned char>(tag[i]) & 0xc0) != 0x80 && ++chars > 40) {
                tag.resize(i);
                break;
            }
        }
        if (!tag.empty() && !contains_tag(tags, tag)) tags.push_back(std::move(tag));
    }
    return tags;
}

bool apply_tags(core::ImageItem& image, const Tags& add, const Tags& remove = {}) {
    auto& tags = image.tags;
    bool changed = false;
    for (const auto& tag : add) {
        if (contains_tag(tags, tag)) continue;
        tags.push_back(tag);
        changed = true;
    }
    changed |= std::erase_if(tags, [&](const auto& tag) { return contains_tag(remove, tag); }) > 0;
    if (changed) {
        std::ranges::sort(tags, [](const auto& a, const auto& b) {
            return core::to_lower_ascii(a) < core::to_lower_ascii(b);
        });
    }
    return changed;
}

core::ImageItem* image_for(core::Store& store, const std::string& id) {
    const auto found = store.id_to_idx_.find(id);
    return found == store.id_to_idx_.end() ? nullptr : &store.images_[found->second];
}

core::UserAccount* user_for(core::Store& store, const std::string& id) {
    const auto found = std::ranges::find(store.users_, id, &core::UserAccount::id);
    return found == store.users_.end() ? nullptr : &*found;
}

bool user_can_see(core::Store& store, const core::ImageItem* image, const core::UserAccount& user) {
    if (!image || !image->visible) return false;
    std::unordered_set<std::string> ratings;
    for (const auto& tag : core::normalize_rating_selection(user.rating_tags, !user.has_rating_scope, user.rating_unlocked)) {
        ratings.insert(core::to_lower_ascii(tag));
    }
    return store.image_allowed_by_rating_locked(*image, false, ratings);
}

template<class Record>
Record* pending(std::vector<Record>& records, const std::string& id, const std::string& exclude = "") {
    const auto found = std::ranges::find_if(records, [&](const auto& item) {
        return item.id == id && item.status == "pending" && (exclude.empty() || item.user_id != exclude);
    });
    return found == records.end() ? nullptr : &*found;
}

template<class Record>
void decide(Record& item, bool approve, const std::string& reviewer, const std::string& reason = "") {
    item.status = approve ? "approved" : "rejected";
    item.reviewed_by = reviewer;
    item.reviewed_utc = core::now_utc_iso();
    item.reject_reason = approve ? "" : reason;
}

void apply_duplicate_tags(core::Store& store, const core::ImageItem& image, const Tags& tags) {
    if (apply_tags(*image_for(store, image.id), tags)) {
        ++store.revision_;
        store.save_library_locked();
    }
}

struct TemporaryFile {
    fs::path path;
    ~TemporaryFile() { sakura::util::remove_quiet(path); }
};

std::optional<std::string> upload_folder(std::string folder) {
    folder = sakura::util::trim(folder);
    return normalize_target_folder(folder.empty() ? "新增上传" : folder);
}

bool preview(core::Store& store, const http::Request& req, http::Response& resp,
             const std::string& prefix, const core::UserAccount* user) {
    constexpr std::string_view suffix = "/preview";
    const auto length = req.path.size() - prefix.size() - suffix.size();
    const auto id = req.path.substr(prefix.size(), length);
    const auto it = std::ranges::find(store.uploads_, id, &core::UploadSubmission::id);
    if (it == store.uploads_.end() || (user && (it->status != "pending" || it->user_id == user->id))) {
        return reject(resp, 404, "图片不存在");
    }
    const auto file = store.pending_upload_path(it->temp_file);
    std::error_code ec;
    if (file.empty() || !fs::is_regular_file(file, ec)) return reject(resp, 404, "文件已被移除");
    const auto path_utf8 = utf8_path(file);
    if (!img::is_supported_image_ext(path_utf8)) return reject(resp, 404, "不支持的预览文件类型");
    resp.file_path = path_utf8;
    resp.content_type = img::mime_for_ext(resp.file_path);
    resp.set_header("Content-Disposition", "inline");
    resp.set_header("Cache-Control", "no-store");
    return true;
}

json application_json(const core::PermissionApplication& item) {
    const auto nullable = [](const std::string& text) { return text.empty() ? json(nullptr) : json(text); };
    return {{"id", item.id}, {"userId", item.user_id}, {"username", item.username}, {"kinds", item.kinds},
        {"reason", item.reason}, {"createdUtc", item.created_utc}, {"status", item.status},
        {"reviewedBy", nullable(item.reviewed_by)}, {"reviewedUtc", nullable(item.reviewed_utc)},
        {"rejectReason", nullable(item.reject_reason)}};
}

bool review_user(core::Store& store, const http::Request& req, http::Response& resp, const std::string& user_id) {
    const std::string preview_prefix = "/api/user/moderation/uploads/";
    const bool is_preview = req.method == "GET" && req.path.starts_with(preview_prefix) && req.path.ends_with("/preview");
    const bool moderation = req.path == "/api/user/moderation";
    const bool direct_tags = req.method == "POST" && req.path == "/api/user/image-tags";
    const bool direct_upload = req.method == "POST" && req.path == "/api/user/direct-upload";
    const bool rules = req.path == "/api/user/review-rules";
    const bool permission = req.path == "/api/user/review-permission";
    if (!is_preview && !moderation && !direct_tags && !direct_upload && !rules && !permission) return false;

    const auto can_review = [&](const core::UserAccount& user, const std::string& kind) {
        return user.rules_ack_hash == store.review_rules_hash_locked()
            && std::ranges::find(user.review_permissions, kind) != user.review_permissions.end();
    };
    if (req.method != "POST") {
        std::shared_lock lock(store.mutex());
        const auto* user = user_for(store, user_id);
        if (!user || user->banned) {
            return reject(resp, is_preview ? 404 : 401, is_preview ? "图片不存在" : "请先登录");
        }
        if (req.method != "GET") return false;
        if (rules) {
            const auto hash = store.review_rules_hash_locked();
            const bool acknowledged = user->rules_ack_hash == hash;
            return reply(resp, {{"tag", store.effective_tag_rules_locked()}, {"upload", store.effective_upload_rules_locked()},
                {"hash", hash}, {"acknowledged", acknowledged}, {"acknowledgedUtc", acknowledged ? json(user->rules_ack_utc) : json(nullptr)},
                {"pendingKinds", acknowledged ? json::array() : json(user->review_permissions)}, {"permissions", user->review_permissions}});
        }
        if (permission) {
            const core::PermissionApplication* last = nullptr;
            for (const auto& item : store.permissions_) {
                if (item.user_id == user_id && (!last || item.created_utc >= last->created_utc)) last = &item;
            }
            return reply(resp, {{"permissions", user->review_permissions}, {"application", last ? application_json(*last) : json(nullptr)}});
        }
        if (is_preview) {
            if (!can_review(*user, "upload")) return reject(resp, 404, "图片不存在");
            return preview(store, req, resp, preview_prefix, user);
        }
        auto uploads = json::array(), suggestions = json::array();
        if (can_review(*user, "upload")) {
            for (auto it = store.uploads_.rbegin(); it != store.uploads_.rend(); ++it) {
                if (it->status != "pending" || it->user_id == user_id) continue;
                uploads.push_back({{"id", it->id}, {"fileName", it->file_name}, {"tags", it->tags},
                    {"createdUtc", it->created_utc}, {"username", it->username}, {"previewUrl", preview_prefix + it->id + "/preview"}});
            }
        }
        if (can_review(*user, "tag")) {
            for (auto it = store.suggestions_.rbegin(); it != store.suggestions_.rend(); ++it) {
                if (it->status != "pending" || it->user_id == user_id || !user_can_see(store, image_for(store, it->image_id), *user)) continue;
                suggestions.push_back({{"id", it->id}, {"imageId", it->image_id}, {"tags", it->tags},
                    {"createdUtc", it->created_utc}, {"username", it->username}, {"note", it->note}});
            }
        }
        return reply(resp, {{"uploads", uploads}, {"suggestions", suggestions}});
    }

    if (direct_upload) {
        {
            std::shared_lock lock(store.mutex());
            const auto* user = user_for(store, user_id);
            if (!user || user->banned) return reject(resp, 401, "请先登录");
            if (store.scan_running_) return reject(resp, 409, "图库索引更新中，请稍后重试");
            if (!can_review(*user, "upload")) return reject(resp, 403, "没有图片审核权限");
        }
        std::unordered_map<std::string, std::string> fields;
        std::vector<http::MultipartFile> files;
        if (!req.parse_multipart(fields, files)) return reject(resp, 400, "请求必须是 multipart/form-data");
        const auto file = std::ranges::find_if(files, [](const auto& item) { return !item.data.empty(); });
        if (file == files.end()) return reject(resp, 400, "没有收到图片文件");
        if (file->data.size() > max_upload_bytes) return reject(resp, 400, "单张图片不能超过 64 MB");
        const auto tags = clean_tags(core::split_tags(fields["tags"]));
        if (tags.empty() || tags.size() > 10) return reject(resp, 400, "标签数量须为 1 到 10");
        const auto folder = upload_folder(fields["folder"]);
        if (!folder) return reject(resp, 400, "文件夹名不合法");

        if (!img::is_supported_image_ext(file->filename)) return reject(resp, 400, "不支持的图片格式");
        const auto ext = path_from_utf8(file->filename).extension();
        const TemporaryFile staged{store.paths().review_uploads_dir / ("direct-" + crypto::random_hex(12) + utf8_path(ext))};
        std::ofstream out(staged.path, std::ios::binary);
        out.write(file->data.data(), static_cast<std::streamsize>(file->data.size()));
        out.close();
        if (!out) return reject(resp, 400, "暂存图片失败");

        bool duplicate = false;
        std::string error;
        std::optional<core::ImageItem> image;
        {
            std::unique_lock lock(store.mutex());
            const auto* user = user_for(store, user_id);
            if (!user || user->banned) return reject(resp, 401, "请先登录");
            if (store.scan_running_) return reject(resp, 409, "图库索引更新中，请稍后重试");
            if (!can_review(*user, "upload")) return reject(resp, 403, "没有图片审核权限");
            image = import_image_locked(store, staged.path, *folder, file->filename, tags, false, duplicate, error);
            if (image && duplicate) apply_duplicate_tags(store, *image, tags);
        }
        if (!image) return reject(resp, 400, error);
        return reply(resp, {{"ok", true}, {"image", {{"id", image->id}, {"fileName", image->file_name()},
            {"folder", *folder}, {"tags", tags}, {"size", file->data.size()}, {"duplicate", duplicate}}}});
    }

    std::unique_lock lock(store.mutex());
    auto* user = user_for(store, user_id);
    if (!user || user->banned) return reject(resp, 401, "请先登录");
    if (rules) {
        user->rules_ack_hash = store.review_rules_hash_locked();
        user->rules_ack_utc = core::now_utc_iso();
        store.save_users_locked();
        return reply(resp, {{"ok", true}, {"acknowledgedUtc", user->rules_ack_utc}});
    }
    if (permission) {
        const auto body = json::parse(req.body, nullptr, false);
        Tags kinds;
        const auto& raw = field(body, "kinds");
        if (raw.is_array()) {
            for (const auto& kind : raw) {
                if (kind != "upload" && kind != "tag") continue;
                auto value = kind.get<std::string>();
                if (!contains_tag(kinds, value)) kinds.push_back(std::move(value));
            }
        }
        const auto reason = sakura::util::trim(string_field(body, "reason"));
        if (kinds.empty()) return reject(resp, 400, "请选择图片审核、标签审核中的至少一项");
        const auto length = sakura::util::utf8_codepoints(reason);
        if (length < 5 || length > 500) return reject(resp, 400, "请填写 5 到 500 字的申请理由");
        auto item = std::ranges::find_if(store.permissions_, [&](const auto& candidate) {
            return candidate.user_id == user_id && candidate.status == "pending";
        });
        if (item == store.permissions_.end()) {
            auto& created = store.permissions_.emplace_back();
            created.id = crypto::random_hex(12);
            created.user_id = user_id;
            created.username = user->username;
            item = std::prev(store.permissions_.end());
        }
        item->kinds = kinds;
        item->reason = reason;
        item->created_utc = core::now_utc_iso();
        store.save_reviews_locked();
        return reply(resp, {{"ok", true}, {"application", application_json(*item)}});
    }
    if (store.scan_running_) return reject(resp, 409, "图库索引更新中，请稍后重试");

    const auto body = json::parse(req.body, nullptr, false);
    if (!body.is_object()) return reject(resp, 400, "无效的请求内容");
    if (direct_tags) {
        if (!can_review(*user, "tag")) return reject(resp, 403, "没有标签审核权限");
        const auto id = sakura::util::trim(string_field(body, "imageId"));
        if (id.empty()) return reject(resp, 400, "缺少图片 id");
        const auto add = clean_tags(field(body, "add")), remove = clean_tags(field(body, "remove"));
        if ((add.empty() && remove.empty()) || add.size() > 10) return reject(resp, 400, "没有有效标签改动或添加超过 10 项");
        if (std::ranges::any_of(remove, core::is_gated_rating)) return reject(resp, 400, "分级标签只能由站长调整");
        auto* image = image_for(store, id);
        if (!user_can_see(store, image, *user)) return reject(resp, 404, "图片不存在");
        const bool changed = apply_tags(*image, add, remove);
        if (changed) {
            ++store.revision_;
            store.save_library_locked();
        }
        return reply(resp, {{"ok", true}, {"changed", changed ? 1 : 0},
            {"add", add}, {"remove", remove}, {"tags", image->tags}});
    }

    const auto kind = sakura::util::trim(string_field(body, "kind"));
    const auto action = sakura::util::trim(string_field(body, "action"));
    const auto reason = sakura::util::trim(string_field(body, "reason"));
    if ((kind != "tag" && kind != "upload") || (action != "approve" && action != "reject")) {
        return reject(resp, 400, "审核类型或动作不合法");
    }
    if (!can_review(*user, kind)) return reject(resp, 403, "没有对应审核权限");
    if (sakura::util::utf8_codepoints(reason) > 500) return reject(resp, 400, "拒绝原因最多 500 字");
    const bool approve = action == "approve";
    const auto id = string_field(body, "id");
    const auto& requested_tags = field(body, "tags");
    if (kind == "tag") {
        auto* item = pending(store.suggestions_, id, user_id);
        if (!item) return reject(resp, 404, "待审标签不存在");
        if (approve) {
            auto* image = image_for(store, item->image_id);
            if (!user_can_see(store, image, *user)) return reject(resp, 404, "目标图片不存在");
            const auto tags = requested_tags.is_null() ? clean_tags(json(item->tags)) : clean_tags(requested_tags);
            if (tags.empty() || tags.size() > 10) return reject(resp, 400, "标签数量须为 1 到 10");
            if (apply_tags(*image, tags)) {
                ++store.revision_;
                store.save_library_locked();
            }
            item->tags = tags;
        }
        decide(*item, approve, user->username, reason);
        store.save_reviews_locked();
        return reply(resp, {{"ok", true}});
    }

    auto* item = pending(store.uploads_, id, user_id);
    if (!item) return reject(resp, 404, "待审图片不存在");
    const auto staged = store.pending_upload_path(item->temp_file);
    json result = {{"ok", true}};
    if (approve) {
        const auto folder = upload_folder(string_field(body, "folder"));
        if (!folder) return reject(resp, 400, "文件夹名不合法");
        const auto tags = requested_tags.is_null() ? clean_tags(json(item->tags)) : clean_tags(requested_tags);
        if (tags.empty() || tags.size() > 10) return reject(resp, 400, "标签数量须为 1 到 10");
        if (staged.empty()) return reject(resp, 404, "待审文件不存在");
        bool duplicate = false;
        std::string error;
        const auto image = import_image_locked(store, staged, *folder, item->file_name, tags, false, duplicate, error);
        if (!image) return reject(resp, 400, error);
        if (duplicate) apply_duplicate_tags(store, *image, tags);
        item->target_folder = *folder;
        item->image_id = image->id;
        result.update(json{{"imageId", image->id}, {"folder", *folder}});
    }
    decide(*item, approve, user->username, reason);
    store.save_reviews_locked();
    sakura::util::remove_quiet(staged);
    return reply(resp, result);
}

bool review_admin(core::Store& store, const http::Request& req, http::Response& resp, bool is_admin) {
    const std::string prefix = "/api/admin/review/uploads/";
    const bool is_preview = req.method == "GET" && req.path.starts_with(prefix) && req.path.ends_with("/preview");
    const bool grants = req.path == "/api/admin/review/permissions/set";
    const bool permission = req.path == "/api/admin/review/permissions";
    const bool uploads = req.path == "/api/admin/review/uploads";
    const bool suggestions = req.path == "/api/admin/review/suggestions";
    const bool deletions = req.path == "/api/admin/review/deletions";
    if (!is_preview && (req.method != "POST" || !(grants || permission || uploads || suggestions || deletions))) return false;
    if (!is_admin) return reject(resp, 404, "未找到");
    if (is_preview) {
        std::shared_lock lock(store.mutex());
        return preview(store, req, resp, prefix, nullptr);
    }
    const auto body = json::parse(req.body, nullptr, false);
    if (!body.is_object()) return reject(resp, 400, "无效的请求内容");
    std::unique_lock lock(store.mutex());
    if (grants) {
        auto* user = user_for(store, sakura::util::trim(string_field(body, "userId")));
        if (!user) return reject(resp, 404, "用户不存在");
        const auto& raw = field(body, "kinds");
        if (!raw.is_null() && !raw.is_array()) return reject(resp, 400, "审核权限只能是 upload 或 tag");
        Tags kinds;
        for (const auto& kind : raw) {
            if (kind != "upload" && kind != "tag") return reject(resp, 400, "审核权限只能是 upload 或 tag");
            const auto value = kind.get<std::string>();
            if (!contains_tag(kinds, value)) kinds.push_back(value);
        }
        user->review_permissions = kinds;
        store.save_users_locked();
        return reply(resp, {{"ok", true}, {"permissions", kinds}});
    }

    const auto reviewer = store.admin_.username;
    const auto action = core::to_lower_ascii(sakura::util::trim(string_field(body, "action")));
    const auto reason = sakura::util::trim(string_field(body, "reason"));
    if (action != "approve" && action != "reject") return reject(resp, 400, "action 只能是 approve 或 reject");
    if (sakura::util::utf8_codepoints(reason) > 500) return reject(resp, 400, "拒绝原因最多 500 字");
    const bool approve = action == "approve";
    if (permission) {
        auto* item = pending(store.permissions_, string_field(body, "id"));
        if (!item) return reject(resp, 404, "申请不存在或已处理");
        auto* user = user_for(store, item->user_id);
        if (!user) {
            if (approve) {
                decide(*item, false, reviewer, "申请用户已不存在，申请自动作废");
                store.save_reviews_locked();
                return reject(resp, 404, "申请用户已不存在，申请已自动作废");
            }
            decide(*item, false, reviewer, reason);
            store.save_reviews_locked();
            return reply(resp, {{"ok", true}, {"permissions", json::array()}});
        }
        if (approve) {
            for (const auto& kind : item->kinds) {
                if ((kind == "upload" || kind == "tag") && !contains_tag(user->review_permissions, kind)) {
                    user->review_permissions.push_back(kind);
                }
            }
            store.save_users_locked();
        }
        decide(*item, approve, reviewer, reason);
        store.save_reviews_locked();
        return reply(resp, {{"ok", true}, {"permissions", user->review_permissions}});
    }

    const auto& items = field(body, deletions ? "ids" : "items");
    if (!items.is_array() || items.empty()) return reject(resp, 400, "没有指定要审核的条目");
    const auto folder = uploads && approve ? upload_folder(string_field(body, "folder")) : std::optional<std::string>{""};
    if (!folder) return reject(resp, 400, "文件夹名不合法");

    if (approve && store.scan_running_) return reject(resp, 409, "图库索引更新中，请稍后重试");
    auto done = json::array(), errors = json::array();
    bool review_changed = false, library_changed = false;
    std::vector<fs::path> staged_cleanup;
    std::unordered_set<std::string> deletion_ids;
    for (const auto& request : items) {
        if (uploads) {
            auto* item = pending(store.uploads_, string_field(request, "id"));
            if (!item) continue;
            const auto staged = store.pending_upload_path(item->temp_file);
            json row = {{"id", item->id}, {"fileName", item->file_name}};
            if (approve) {
                const auto& raw = field(request, "tags");
                const auto tags = raw.is_null() ? clean_tags(json(item->tags)) : clean_tags(raw);
                bool duplicate = false;
                std::string error = "待审文件已不存在";
                const auto image = staged.empty() ? std::nullopt
                    : import_image_locked(store, staged, *folder, item->file_name, tags, false, duplicate, error);
                if (!image) {
                    row["error"] = error;
                    errors.push_back(row);
                    continue;
                }
                if (duplicate) apply_duplicate_tags(store, *image, tags);
                item->image_id = image->id;
                item->target_folder = *folder;
                row.update(json{{"imageId", image->id}, {"tags", tags}, {"folder", *folder}});
                if (duplicate) row["duplicate"] = true;
                else row["path"] = image->path;
            } else {
                row["status"] = "rejected";
            }
            decide(*item, approve, reviewer, reason);
            review_changed = true;
            staged_cleanup.push_back(staged);
            done.push_back(row);
        } else if (suggestions) {
            auto* item = pending(store.suggestions_, string_field(request, "id"));
            if (!item) continue;
            json row = {{"id", item->id}, {"imageId", item->image_id}};
            if (approve) {
                auto* image = image_for(store, item->image_id);
                if (!image) {
                    decide(*item, false, reviewer, "目标图片已不存在，建议自动作废");
                    review_changed = true;
                    row["error"] = "图片已不存在，建议已作废";
                    errors.push_back(row);
                    continue;
                }
                const auto& raw = field(request, "tags");
                item->tags = raw.is_null() ? clean_tags(json(item->tags)) : clean_tags(raw);
                const bool changed = apply_tags(*image, item->tags);
                library_changed |= changed;
                row.update(json{{"tags", item->tags}, {"changed", changed ? 1 : 0}});
            } else {
                row["status"] = "rejected";
            }
            decide(*item, approve, reviewer, reason);
            review_changed = true;
            done.push_back(row);
        } else {
            if (deletion_ids.size() == 200) break;
            if (!request.is_string()) continue;
            const auto id = request.get<std::string>();
            if (sakura::util::trim(id).empty() || !deletion_ids.insert(id).second) continue;
            auto* item = pending(store.deletions_, id);
            if (!item) continue;
            const auto image_id = item->image_id;
            if (approve) {
                const auto* image = image_for(store, image_id);
                if (!image) {
                    decide(*item, false, reviewer, "图片已不存在");
                    review_changed = true;
                    errors.push_back({{"id", id}, {"error", "图片已不存在"}});
                    continue;
                }
                const auto relative = image->path;
                std::string error;
                if (!trash_image_locked(store, relative, error)) {
                    errors.push_back({{"id", id}, {"error", error}});
                    continue;
                }
            }
            decide(*item, approve, reviewer, reason);
            review_changed = true;
            if (approve) {
                const auto invalidate = [&](auto& entries) {
                    for (auto& entry : entries) {
                        if (entry.image_id == image_id && entry.status == "pending") {
                            decide(entry, false, "system", "目标图片已从图库移除");
                        }
                    }
                };
                invalidate(store.suggestions_);
                invalidate(store.deletions_);
            }
            done.push_back(id);
        }
    }
    if (library_changed) {
        ++store.revision_;
        store.save_library_locked();
    }
    if (review_changed) store.save_reviews_locked();
    for (const auto& file : staged_cleanup) sakura::util::remove_quiet(file);
    json result = {{"ok", errors.empty()}, {"action", action}};
    if (uploads && !approve) {
        result.update(json{{"rejected", done.size()}, {"items", done}});
    } else if (deletions) {
        result.update(json{{approve ? "approved" : "rejected", done.size()}, {"errors", errors}});
    } else {
        result.update(json{{uploads ? "added" : "approved", done.size()}, {"failed", errors.size()},
            {"items", done}, {"errors", errors}});
        if (uploads) result["folder"] = *folder;
    }
    return reply(resp, result);
}

}

bool review_routes(core::Store& store, const http::Request& req, http::Response& resp,
                   const std::string& user_id, bool is_admin) {
    if (req.path.starts_with("/api/user/")) return review_user(store, req, resp, user_id);
    if (req.path.starts_with("/api/admin/")) return review_admin(store, req, resp, is_admin);
    return false;
}

}
