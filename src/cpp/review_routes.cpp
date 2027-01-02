#include "paths.hpp"
#include "review_routes.hpp"

#include "admin_routes.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"
#include "route_common.hpp"
#include "util.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <tuple>

namespace sakura::api {
namespace {

namespace fs = std::filesystem;
using Tags = std::vector<std::string>;

constexpr size_t max_upload_bytes = 64 * 1024 * 1024;

const json& field(const json& obj, const char* key) {
    static const json kNull;
    const auto item = obj.find(key);
    return item == obj.end() ? kNull : *item;
}

bool contains_tag(const Tags& tags, const std::string& tag) {
    const auto key = core::to_lower_ascii(tag);
    return std::ranges::any_of(tags, [&](const auto& current) {
        return core::to_lower_ascii(current) == key;
    });
}

bool contains_gated_rating(const core::Store& store, const Tags& tags) {
    const auto is_rating = [&](const std::string& tag) {
        return core::is_gated_rating(tag) || core::is_gated_rating(store.canonicalize_tag_locked(tag));
    };
    if (std::ranges::any_of(tags, is_rating)) return true;
    const auto expanded = store.expand_implies_locked(tags);
    return std::ranges::any_of(expanded, is_rating);
}

Tags clean_tags(const json& raw) {
    Tags tags;
    if (!raw.is_array()) return tags;
    for (const auto& item : raw) {
        if (!item.is_string()) continue;
        auto tag = core::normalize_tag(item.get<std::string>());
        if (!tag.empty() && !contains_tag(tags, tag)) tags.push_back(std::move(tag));
    }
    return tags;
}

bool user_can_see(core::Store& store, const core::ImageItem* image, const core::UserAccount& user) {
    if (!image || !image->visible || store.is_folder_locked_locked(image->folder)) return false;
    std::unordered_set<std::string> ratings;
    for (const auto& tag : core::normalize_rating_selection(user.rating_tags, !user.has_rating_scope, user.rating_unlocked)) {
        ratings.insert(core::to_lower_ascii(tag));
    }
    return core::image_allowed_by_rating(*image, false, ratings);
}

bool reviewer_can_see_upload(const core::Store& store, const core::UploadSubmission& item, const core::UserAccount& user) {
    // 凡原始标签（含规范化与蕴含展开）包含 R18/Coser 的待审稿件仅限站长审核，防止非站长无锁预览或剥离分级标签。
    if (contains_gated_rating(store, item.tags)) return false;
    const auto selected = core::normalize_rating_selection(user.rating_tags, !user.has_rating_scope, user.rating_unlocked);
    std::unordered_set<std::string> allowed;
    for (const auto& tag : selected) allowed.insert(core::to_lower_ascii(tag));
    const auto is_ai = [&](const std::string& tag) {
        return core::to_lower_ascii(tag) == "ai" ||
               core::to_lower_ascii(store.canonicalize_tag_locked(tag)) == "ai";
    };
    const auto expanded = store.expand_implies_locked(item.tags);
    const bool has_ai = std::ranges::any_of(item.tags, is_ai) || std::ranges::any_of(expanded, is_ai);
    if (has_ai) return allowed.contains("ai");
    return allowed.contains("all_ages");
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

void commit_review_tags_locked(core::Store& store, core::TagWrite write, const char* source) {
    if (write.images.empty()) return;
    core::TagBatchRecord record{crypto::random_hex(16), core::now_utc_iso(), source, {}, false, {}, {}};
    for (auto& update : write.images) record.items.push_back(std::move(update.delta));
    write.batches.emplace(store.tag_batches_).push_back(std::move(record));
    store.commit_tag_write_locked(std::move(write));
}

bool commit_review_tags_locked(core::Store& store, core::ImageItem& image, const core::ImageTagEdit& edit,
                              const char* source) {
    auto update = store.build_tag_update_locked(image, edit, true);
    if (!update.changed()) return false;
    core::TagWrite write;
    write.images.push_back(std::move(update));
    commit_review_tags_locked(store, std::move(write), source);
    return true;
}

void apply_duplicate_tags_locked(core::Store& store, const core::ImageItem& image, const Tags& tags) {
    commit_review_tags_locked(store, *store.find_image_locked(image.id), {tags, {}, {}}, "review");
}

struct SuggestionTagEdit {
    core::ImageTagEdit edit;
    std::optional<size_t> update_index;
};

std::optional<std::string> upload_folder(std::string folder) {
    folder = sakura::util::trim(folder);
    return normalize_target_folder(folder.empty() ? "新增上传" : folder);
}

bool preview(core::Store& store, const http::Request& req, http::Response& resp,
             const std::string& prefix, const core::UserAccount* user) {
    constexpr std::string_view suffix = "/preview";
    if (req.path.size() <= prefix.size() + suffix.size()) return fail_json(resp, 404, "图片不存在");
    const auto length = req.path.size() - prefix.size() - suffix.size();
    const auto id = req.path.substr(prefix.size(), length);
    const auto it = std::ranges::find(store.uploads_, id, &core::UploadSubmission::id);
    if (it == store.uploads_.end() ||
        (user && (it->status != "pending" || it->user_id == user->id || !reviewer_can_see_upload(store, *it, *user)))) {
        return fail_json(resp, 404, "图片不存在");
    }
    const auto file = store.pending_upload_path(it->temp_file);
    std::error_code ec;
    if (file.empty() || !fs::is_regular_file(file, ec)) return fail_json(resp, 404, "文件已被移除");
    const auto path_utf8 = utf8_path(file);
    if (!img::is_supported_image_ext(path_utf8)) return fail_json(resp, 404, "不支持的预览文件类型");
    resp.file_path = path_utf8;
    resp.content_type = img::mime_for_ext(resp.file_path);
    resp.set_header("Content-Disposition", "inline");
    resp.set_header("Cache-Control", "no-store");
    return true;
}

json application_json(const core::PermissionApplication& item) {
    return {{"id", item.id}, {"userId", item.user_id}, {"username", item.username}, {"kinds", item.kinds},
        {"reason", item.reason}, {"createdUtc", item.created_utc}, {"status", item.status},
        {"reviewedBy", nullable_str(item.reviewed_by)}, {"reviewedUtc", nullable_str(item.reviewed_utc)},
        {"rejectReason", nullable_str(item.reject_reason)}};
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
        const auto* user = store.find_user_locked(user_id);
        if (!user || user->banned) {
            return fail_json(resp, is_preview ? 404 : 401, is_preview ? "图片不存在" : "请先登录");
        }
        if (req.method != "GET") return false;
        if (rules) {
            const auto hash = store.review_rules_hash_locked();
            const bool acknowledged = user->rules_ack_hash == hash;
            return reply_json(resp, {{"tag", store.effective_tag_rules_locked()}, {"upload", store.effective_upload_rules_locked()},
                {"hash", hash}, {"acknowledged", acknowledged}, {"acknowledgedUtc", acknowledged ? json(user->rules_ack_utc) : json(nullptr)},
                {"pendingKinds", acknowledged ? json::array() : json(user->review_permissions)}, {"permissions", user->review_permissions}});
        }
        if (permission) {
            const core::PermissionApplication* last = nullptr;
            for (const auto& item : store.permissions_) {
                if (item.user_id == user_id && (!last || item.created_utc >= last->created_utc)) last = &item;
            }
            return reply_json(resp, {{"permissions", user->review_permissions}, {"application", last ? application_json(*last) : json(nullptr)}});
        }
        if (is_preview) {
            if (!can_review(*user, "upload")) return fail_json(resp, 404, "图片不存在");
            return preview(store, req, resp, preview_prefix, user);
        }
        auto uploads = json::array(), suggestions = json::array();
        if (can_review(*user, "upload")) {
            for (auto it = store.uploads_.rbegin(); it != store.uploads_.rend(); ++it) {
                if (it->status != "pending" || it->user_id == user_id) continue;
                if (!reviewer_can_see_upload(store, *it, *user)) continue;
                uploads.push_back({{"id", it->id}, {"fileName", it->file_name}, {"tags", it->tags},
                    {"createdUtc", it->created_utc}, {"username", it->username}, {"previewUrl", preview_prefix + it->id + "/preview"}});
            }
        }
        if (can_review(*user, "tag")) {
            for (auto it = store.suggestions_.rbegin(); it != store.suggestions_.rend(); ++it) {
                if (it->status != "pending" || it->user_id == user_id || !user_can_see(store, store.find_image_locked(it->image_id), *user)) continue;
                suggestions.push_back({{"id", it->id}, {"imageId", it->image_id}, {"tags", it->tags},
                    {"createdUtc", it->created_utc}, {"username", it->username}, {"note", it->note}});
            }
        }
        return reply_json(resp, {{"uploads", uploads}, {"suggestions", suggestions}});
    }

    if (direct_upload) {
        {
            std::shared_lock lock(store.mutex());
            const auto* user = store.find_user_locked(user_id);
            if (!user || user->banned) return fail_json(resp, 401, "请先登录");
            if (store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");
            if (!can_review(*user, "upload")) return fail_json(resp, 403, "没有图片审核权限");
        }
        std::unordered_map<std::string, std::string> fields;
        std::vector<http::MultipartFile> files;
        if (!req.parse_multipart(fields, files)) return fail_json(resp, 400, "请求必须是 multipart/form-data");
        const auto file = std::ranges::find_if(files, [](const auto& item) { return !item.data.empty(); });
        if (file == files.end()) return fail_json(resp, 400, "没有收到图片文件");
        if (file->data.size() > max_upload_bytes) return fail_json(resp, 400, "单张图片不能超过 64 MB");
        const auto tags = clean_tags(core::split_tags(fields["tags"]));
        if (tags.empty() || tags.size() > 10) return fail_json(resp, 400, "标签数量须为 1 到 10");
        const auto folder = upload_folder(fields["folder"]);
        if (!folder) return fail_json(resp, 400, "文件夹名不合法");

        if (!img::is_supported_image_ext(file->filename)) return fail_json(resp, 400, "不支持的图片格式");
        const auto ext = path_from_utf8(file->filename).extension();
        const TemporaryFile staged{store.paths().review_uploads_dir / ("direct-" + crypto::random_hex(12) + utf8_path(ext))};
        std::ofstream out(staged.path, std::ios::binary);
        out.write(file->data.data(), static_cast<std::streamsize>(file->data.size()));
        out.close();
        if (!out) return fail_json(resp, 400, "暂存图片失败");

        auto prepared = prepare_staged_upload(staged.path, *folder, file->filename);
        bool duplicate = false;
        std::string error;
        std::optional<core::ImageItem> image;
        {
            std::unique_lock lock(store.mutex());
            const auto* user = store.find_user_locked(user_id);
            if (!user || user->banned) return fail_json(resp, 401, "请先登录");
            if (store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");
            if (!can_review(*user, "upload")) return fail_json(resp, 403, "没有图片审核权限");
            if (store.is_folder_locked_locked(*folder)) return fail_json(resp, 403, "加密目录仅限站长直接管理");
            auto folder_tags = store.folder_tags_for_locked(*folder);
            if (contains_gated_rating(store, tags) || contains_gated_rating(store, folder_tags)) {
                return fail_json(resp, 400, "分级标签只能由站长调整");
            }
            image = commit_prepared_upload_locked(store, prepared, tags, false, duplicate, error);
            if (image && duplicate) {
                if (!user_can_see(store, &*image, *user)) return fail_json(resp, 409, "图片已存在或无权修改");
                if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
                apply_duplicate_tags_locked(store, *image, tags);
            }
        }
        if (!image) return fail_json(resp, 400, error);
        return reply_json(resp, {{"ok", true}, {"image", {{"id", image->id}, {"fileName", image->file_name()},
            {"folder", *folder}, {"tags", tags}, {"size", file->data.size()}, {"duplicate", duplicate}}}});
    }

    std::unique_lock lock(store.mutex());
    auto* user = store.find_user_locked(user_id);
    if (!user || user->banned) return fail_json(resp, 401, "请先登录");
    if (rules) {
        user->rules_ack_hash = store.review_rules_hash_locked();
        user->rules_ack_utc = core::now_utc_iso();
        const auto ack_utc = user->rules_ack_utc;
        auto users_snap = store.snapshot_users_locked();
        lock.unlock();
        store.flush_users_snapshot(users_snap);
        return reply_json(resp, {{"ok", true}, {"acknowledgedUtc", ack_utc}});
    }
    if (permission) {
        const auto body = parse_json_body(req);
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
        if (kinds.empty()) return fail_json(resp, 400, "请选择图片审核、标签审核中的至少一项");
        const auto length = sakura::util::utf8_codepoints(reason);
        if (length < 5 || length > 500) return fail_json(resp, 400, "请填写 5 到 500 字的申请理由");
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
        auto app_dto = application_json(*item);
        auto reviews_snap = store.snapshot_reviews_locked();
        lock.unlock();
        store.flush_reviews_snapshot(reviews_snap);
        return reply_json(resp, {{"ok", true}, {"application", std::move(app_dto)}});
    }
    if (store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");

    const auto body = json::parse(req.body, nullptr, false);
    if (!body.is_object()) return fail_json(resp, 400, "无效的请求内容");
    if (direct_tags) {
        if (!can_review(*user, "tag")) return fail_json(resp, 403, "没有标签审核权限");
        const auto id = sakura::util::trim(string_field(body, "imageId"));
        if (id.empty()) return fail_json(resp, 400, "缺少图片 id");
        const auto add = clean_tags(field(body, "add")), remove = clean_tags(field(body, "remove"));
        if ((add.empty() && remove.empty()) || add.size() > 10) return fail_json(resp, 400, "没有有效标签改动或添加超过 10 项");
        auto* image = store.find_image_locked(id);
        if (!user_can_see(store, image, *user)) return fail_json(resp, 404, "图片不存在");
        auto update = store.build_tag_update_locked(*image, {add, remove, {}}, true);
        const auto is_rating = [&](const auto& tag) {
            return core::is_gated_rating(tag) || core::is_gated_rating(store.canonicalize_tag_locked(tag));
        };
        if (std::ranges::any_of(add, is_rating) || std::ranges::any_of(remove, is_rating) ||
            std::ranges::any_of(update.delta.added, is_rating) || std::ranges::any_of(update.delta.removed, is_rating)) {
            return fail_json(resp, 400, "分级标签只能由站长调整");
        }
        if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
        const bool changed = update.changed();
        if (changed) {
            core::TagWrite write;
            write.images.push_back(std::move(update));
            commit_review_tags_locked(store, std::move(write), "direct-tag");
        }
        return reply_json(resp, {{"ok", true}, {"changed", changed ? 1 : 0},
            {"add", add}, {"remove", remove}, {"tags", image->tags}});
    }

    const auto kind = sakura::util::trim(string_field(body, "kind"));
    const auto action = sakura::util::trim(string_field(body, "action"));
    const auto reason = sakura::util::trim(string_field(body, "reason"));
    if ((kind != "tag" && kind != "upload") || (action != "approve" && action != "reject")) {
        return fail_json(resp, 400, "审核类型或动作不合法");
    }
    if (!can_review(*user, kind)) return fail_json(resp, 403, "没有对应审核权限");
    if (sakura::util::utf8_codepoints(reason) > 500) return fail_json(resp, 400, "拒绝原因最多 500 字");
    const bool approve = action == "approve";
    const auto id = string_field(body, "id");
    const auto& requested_tags = field(body, "tags");
    if (kind == "tag") {
        auto* item = pending(store.suggestions_, id, user_id);
        if (!item) return fail_json(resp, 404, "待审标签不存在");
        if (approve) {
            auto* image = store.find_image_locked(item->image_id);
            if (!user_can_see(store, image, *user)) return fail_json(resp, 404, "目标图片不存在");
            const auto tags = requested_tags.is_null() ? clean_tags(json(item->tags)) : clean_tags(requested_tags);
            if (tags.empty() || tags.size() > 10) return fail_json(resp, 400, "标签数量须为 1 到 10");
            auto update = store.build_tag_update_locked(*image, {tags, {}, {}}, true);
            const auto is_rating = [&](const auto& tag) {
                return core::is_gated_rating(tag) || core::is_gated_rating(store.canonicalize_tag_locked(tag));
            };
            if (std::ranges::any_of(tags, is_rating) ||
                std::ranges::any_of(update.delta.added, is_rating) ||
                std::ranges::any_of(update.delta.removed, is_rating)) {
                return fail_json(resp, 400, "分级标签只能由站长调整");
            }
            if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
            if (update.changed()) {
                core::TagWrite write;
                write.images.push_back(std::move(update));
                commit_review_tags_locked(store, std::move(write), "review");
            }
            item->tags = tags;
        }
        decide(*item, approve, user->username, reason);
        auto reviews_snap = store.snapshot_reviews_locked();
        lock.unlock();
        store.flush_reviews_snapshot(reviews_snap);
        return reply_json(resp, {{"ok", true}});
    }

    auto* item = pending(store.uploads_, id, user_id);
    if (!item) return fail_json(resp, 404, "待审图片不存在");
    if (contains_gated_rating(store, item->tags)) return fail_json(resp, 403, "分级投稿仅限站长审核");
    if (!reviewer_can_see_upload(store, *item, *user)) return fail_json(resp, 404, "待审图片不存在");
    const auto staged = store.pending_upload_path(item->temp_file);
    json result = {{"ok", true}};
    if (approve) {
        const auto folder = upload_folder(string_field(body, "folder"));
        if (!folder) return fail_json(resp, 400, "文件夹名不合法");
        if (store.is_folder_locked_locked(*folder)) return fail_json(resp, 403, "加密目录仅限站长直接管理");
        const auto tags = requested_tags.is_null() ? clean_tags(json(item->tags)) : clean_tags(requested_tags);
        if (tags.empty() || tags.size() > 10) return fail_json(resp, 400, "标签数量须为 1 到 10");
        if (staged.empty()) return fail_json(resp, 404, "待审文件不存在");
        auto folder_tags = store.folder_tags_for_locked(*folder);
        if (contains_gated_rating(store, tags) || contains_gated_rating(store, folder_tags)) {
            return fail_json(resp, 400, "分级标签只能由站长调整");
        }
        const auto file_name = item->file_name;
        const auto upload_id = item->id;
        // 锁外完成重压缩与哈希探测，避免大图审批阻塞全站读写。
        lock.unlock();
        auto prepared = prepare_staged_upload(staged, *folder, file_name);
        lock.lock();
        auto* u2 = store.find_user_locked(user_id);
        if (!u2 || u2->banned) return fail_json(resp, 401, "请先登录");
        if (store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");
        if (!can_review(*u2, kind)) return fail_json(resp, 403, "没有对应审核权限");
        item = pending(store.uploads_, upload_id, user_id);
        if (!item) return fail_json(resp, 404, "待审图片不存在");
        if (store.is_folder_locked_locked(*folder)) return fail_json(resp, 403, "加密目录仅限站长直接管理");
        if (contains_gated_rating(store, store.folder_tags_for_locked(*folder))) {
            return fail_json(resp, 400, "分级标签只能由站长调整");
        }
        if (contains_gated_rating(store, item->tags)) return fail_json(resp, 403, "分级投稿仅限站长审核");
        if (!reviewer_can_see_upload(store, *item, *u2)) return fail_json(resp, 404, "待审图片不存在");
        user = u2;
        bool duplicate = false;
        std::string error;
        const auto image = commit_prepared_upload_locked(store, prepared, tags, false, duplicate, error);
        if (!image) return fail_json(resp, 400, error);
        if (duplicate) {
            if (!user_can_see(store, &*image, *user)) return fail_json(resp, 409, "图片已存在或无权修改");
            if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
            apply_duplicate_tags_locked(store, *image, tags);
        }
        item->target_folder = *folder;
        item->image_id = image->id;
        result.update(json{{"imageId", image->id}, {"folder", *folder}});
    }
    decide(*item, approve, user->username, reason);
    auto reviews_snap = store.snapshot_reviews_locked();
    lock.unlock();
    store.flush_reviews_snapshot(reviews_snap);
    sakura::util::remove_quiet(staged);
    return reply_json(resp, result);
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
    if (!is_admin) return fail_json(resp, 404, "未找到");
    if (is_preview) {
        std::shared_lock lock(store.mutex());
        return preview(store, req, resp, prefix, nullptr);
    }
    const auto body = json::parse(req.body, nullptr, false);
    if (!body.is_object()) return fail_json(resp, 400, "无效的请求内容");
    std::unique_lock lock(store.mutex());
    if (grants) {
        auto* user = store.find_user_locked(sakura::util::trim(string_field(body, "userId")));
        if (!user) return fail_json(resp, 404, "用户不存在");
        const auto& raw = field(body, "kinds");
        if (!raw.is_null() && !raw.is_array()) return fail_json(resp, 400, "审核权限只能是 upload 或 tag");
        Tags kinds;
        for (const auto& kind : raw) {
            if (kind != "upload" && kind != "tag") return fail_json(resp, 400, "审核权限只能是 upload 或 tag");
            const auto value = kind.get<std::string>();
            if (!contains_tag(kinds, value)) kinds.push_back(value);
        }
        user->review_permissions = kinds;
        store.save_users_locked();
        return reply_json(resp, {{"ok", true}, {"permissions", kinds}});
    }

    const auto reviewer = store.admin_.username;
    const auto action = core::to_lower_ascii(sakura::util::trim(string_field(body, "action")));
    const auto reason = sakura::util::trim(string_field(body, "reason"));
    if (action != "approve" && action != "reject") return fail_json(resp, 400, "action 只能是 approve 或 reject");
    if (sakura::util::utf8_codepoints(reason) > 500) return fail_json(resp, 400, "拒绝原因最多 500 字");
    const bool approve = action == "approve";
    if (permission) {
        auto* item = pending(store.permissions_, string_field(body, "id"));
        if (!item) return fail_json(resp, 404, "申请不存在或已处理");
        auto* user = store.find_user_locked(item->user_id);
        if (!user) {
            if (approve) {
                decide(*item, false, reviewer, "申请用户已不存在，申请自动作废");
                store.save_reviews_locked();
                return fail_json(resp, 404, "申请用户已不存在，申请已自动作废");
            }
            decide(*item, false, reviewer, reason);
            store.save_reviews_locked();
            return reply_json(resp, {{"ok", true}, {"permissions", json::array()}});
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
        return reply_json(resp, {{"ok", true}, {"permissions", user->review_permissions}});
    }

    const auto& items = field(body, deletions ? "ids" : "items");
    if (!items.is_array() || items.empty()) return fail_json(resp, 400, "没有指定要审核的条目");
    const auto folder = uploads && approve ? upload_folder(string_field(body, "folder")) : std::optional<std::string>{""};
    if (!folder) return fail_json(resp, 400, "文件夹名不合法");

    if (approve && store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");
    if (approve && (uploads || suggestions) && store.tag_batches_corrupt()) {
        return fail_json(resp, 500, "标签批次记录已损坏");
    }
    // 站长批量通过上传时先在写锁外准备图像，再统一短持写锁提交并单次落盘 library.json。
    std::unordered_map<std::string, PreparedUpload> prepared_admin_uploads;
    if (uploads && approve) {
        std::vector<std::tuple<std::string, fs::path, std::string>> to_prepare;
        for (const auto& request : items) {
            auto* item = pending(store.uploads_, string_field(request, "id"));
            if (!item) continue;
            const auto staged = store.pending_upload_path(item->temp_file);
            if (!staged.empty()) to_prepare.emplace_back(item->id, staged, item->file_name);
        }
        lock.unlock();
        for (const auto& [uid, staged, fname] : to_prepare) {
            prepared_admin_uploads.emplace(uid, prepare_staged_upload(staged, *folder, fname));
        }
        lock.lock();
        if (store.scan_running_) return fail_json(resp, 409, "图库索引更新中，请稍后重试");
        if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
    }
    auto done = json::array(), errors = json::array();
    bool review_changed = false;
    bool library_dirty = false;
    core::TagWrite suggestion_write;
    std::unordered_map<core::ImageItem*, SuggestionTagEdit> suggestion_edits;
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
                auto pit = prepared_admin_uploads.find(item->id);
                const auto image = (staged.empty() || pit == prepared_admin_uploads.end()) ? std::nullopt
                    : commit_prepared_upload_locked(store, pit->second, tags, false, duplicate, error, true);
                if (!image) {
                    row["error"] = error;
                    errors.push_back(row);
                    continue;
                }
                if (duplicate) {
                    if (library_dirty) {
                        ++store.revision_;
                        store.save_library_locked();
                        library_dirty = false;
                    }
                    apply_duplicate_tags_locked(store, *image, tags);
                } else {
                    library_dirty = true;
                }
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
                auto* image = store.find_image_locked(item->image_id);
                if (!image) {
                    decide(*item, false, reviewer, "目标图片已不存在，建议自动作废");
                    review_changed = true;
                    row["error"] = "图片已不存在，建议已作废";
                    errors.push_back(row);
                    continue;
                }
                const auto& raw = field(request, "tags");
                item->tags = raw.is_null() ? clean_tags(json(item->tags)) : clean_tags(raw);
                auto& staged = suggestion_edits[image];
                staged.edit.add.insert(staged.edit.add.end(), item->tags.begin(), item->tags.end());
                auto update = store.build_tag_update_locked(*image, staged.edit, true);
                if (staged.update_index) {
                    auto& previous = suggestion_write.images[*staged.update_index];
                    const bool changed = update.tags != previous.tags;
                    previous = std::move(update);
                    row["changed"] = changed ? 1 : 0;
                } else {
                    const bool changed = update.changed();
                    if (changed) {
                        staged.update_index = suggestion_write.images.size();
                        suggestion_write.images.push_back(std::move(update));
                    }
                    row["changed"] = changed ? 1 : 0;
                }
                row["tags"] = item->tags;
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
                const auto* image = store.find_image_locked(image_id);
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
    if (library_dirty) {
        ++store.revision_;
        store.save_library_locked();
    }
    commit_review_tags_locked(store, std::move(suggestion_write), "review");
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
    return reply_json(resp, result);
}

}

bool review_routes(core::Store& store, const http::Request& req, http::Response& resp,
                   const std::string& user_id, bool is_admin) {
    if (req.path.starts_with("/api/user/")) return review_user(store, req, resp, user_id);
    if (req.path.starts_with("/api/admin/")) return review_admin(store, req, resp, is_admin);
    return false;
}

}
