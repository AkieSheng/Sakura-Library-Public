#include "autotag_routes.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <regex>

namespace sakura::api {
namespace {

bool fail(http::Response& resp, int code, const char* message) {
    err_json(resp, code, message);
    return true;
}

int64_t epoch_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

bool worker_token_ok(const core::Store& store, const http::Request& req) {
    const auto token = req.header("x-autotag-token");
    if (token.empty()) return false;
    const auto env_token = env_str("SAKURA_AUTOTAG_TOKEN", "");
    if (!env_token.empty() && crypto::constant_time_eq(token, env_token)) return true;
    std::ifstream input(store.paths().data_dir / ".autotag-token", std::ios::binary);
    std::string file_token;
    return (input >> file_token) && crypto::constant_time_eq(token, file_token);
}

} // namespace

bool autotag_worker_authorized(const core::Store& store, const http::Request& req) {
    if (!sakura::util::is_loopback_ip(req.remote_ip) ||
        !req.header("cf-ray").empty() || !req.header("x-forwarded-for").empty() ||
        !req.header("cf-connecting-ip").empty() || !req.header("forwarded").empty()) {
        return false;
    }
    return worker_token_ok(store, req);
}

bool autotag_worker_routes(core::Store& store, const http::Request& req,
                           http::Response& resp, bool is_admin_csrf_ok) {
    const bool claim = req.path == "/api/admin/autotag/worker/claim";
    if (req.method != "POST" || (!claim && req.path != "/api/admin/autotag/worker/report")) return false;
    if (!is_admin_csrf_ok && !worker_token_ok(store, req)) return fail(resp, 401, "未授权的 Worker 请求");

    std::unique_lock lock(store.mutex());
    const auto now = core::now_utc_iso();
    store.worker_last_seen_utc_ = now;
    store.worker_last_seen_epoch_ = epoch_now();
    if (store.autotag_queue_corrupt()) return fail(resp, 500, "自动标签队列已损坏");
    const auto body = parse_json_body(req);
    auto& queue = store.autotag_queue_;
    if (claim) {
        const auto limit = static_cast<size_t>(std::clamp(body.value("limit", 5), 1, 20));
        json items = json::array();
        for (auto& task : queue) {
            if (items.size() == limit) break;
            if (task.status != "queued") continue;
            const auto* im = store.find_image_locked(task.image_id);
            if (!im) continue;
            task.status = "running";
            task.updated_utc = now;
            items.push_back({{"taskId", task.id}, {"imageId", im->id}, {"name", im->file_name()},
                             {"folder", im->folder}, {"existingTags", im->tags}, {"visible", im->visible},
                             {"thumbUrl", "/img/" + im->id + "/480.jpg"}});
        }
        if (!items.empty()) store.save_autotag_queue_locked();
        ok_json(resp, {{"ok", true}, {"items", std::move(items)}});
        return true;
    }

    std::vector<core::AutotagTask> reports;
    for (const auto& item : body.at("items").get_ref<const json::array_t&>()) {
        const auto tid = item.value("taskId", "");
        if (tid.empty()) continue;
        auto report = item.get<core::AutotagTask>();
        report.id = tid;
        const auto& status = report.status;
        if (status != "ready" && status != "unmatched" && status != "failed" && status != "queued") {
            return fail(resp, 400, "无效的 Worker 任务状态");
        }
        reports.push_back(std::move(report));
    }
    size_t updated = 0;
    for (auto& report : reports) {
        auto task = std::find_if(queue.begin(), queue.end(), [&](const auto& t) { return t.id == report.id; });
        if (task == queue.end()) continue;
        report.image_id = task->image_id;
        report.created_utc = task->created_utc;
        report.applied_batch_id = task->applied_batch_id;
        report.updated_utc = now;
        *task = std::move(report);
        ++updated;
    }
    if (updated) store.save_autotag_queue_locked();
    ok_json(resp, {{"ok", true}, {"updated", updated}});
    return true;
}

bool autotag_admin_routes(core::Store& store, const http::Request& req, http::Response& resp) {
    if (req.path == "/api/admin/autotag/config" && (req.method == "GET" || req.method == "POST")) {
        static std::mutex config_mutex;
        std::lock_guard lock(config_mutex);
        const auto path = store.paths().data_dir / ".autotag-secrets.json";
        json config = json::object();
        std::error_code ec;
        if (std::ifstream input(path, std::ios::binary); input) {
            config = json::parse(input, nullptr, false);
            if (!config.is_object()) return fail(resp, 500, "无法读取自动标签配置");
        } else if (std::filesystem::exists(path, ec) || ec) {
            return fail(resp, 500, "无法读取自动标签配置");
        }
        for (const auto* field : {"SAUCENAO_API_KEY", "saucenaoApiKey", "sauceNaoApiKey",
                                  "PIXIV_COOKIE", "pixivCookie", "wd14Url"}) {
            if (config.contains(field) && !config[field].is_string()) return fail(resp, 500, "自动标签配置格式错误");
        }
        auto key = config.value("SAUCENAO_API_KEY", config.value("saucenaoApiKey", config.value("sauceNaoApiKey", "")));
        auto cookie = config.value("PIXIV_COOKIE", config.value("pixivCookie", ""));
        auto url = config.value("wd14Url", "");
        if (req.method == "POST") {
            const auto body = parse_json_body(req);
            const auto update_secret = [&](std::string& secret, const char* field, const char* clear_field) {
                auto value = body.value(field, "");
                if (body.value(clear_field, false)) secret.clear();
                else if (!value.empty()) secret = std::move(value);
            };
            update_secret(key, "saucenaoApiKey", "clearSaucenaoKey");
            update_secret(cookie, "pixivCookie", "clearPixivCookie");
            url = body.value("wd14Url", url);
            if (!url.empty() && !url.starts_with("http://") && !url.starts_with("https://"))
                return fail(resp, 400, "wd14Url 必须以 http:// 或 https:// 开头");
            const auto payload = json{{"saucenaoApiKey", key}, {"pixivCookie", cookie}, {"wd14Url", url}}.dump();
            const auto temp = path.parent_path() / (".autotag-secrets." + crypto::random_hex(12) + ".tmp");
            std::ofstream output(temp, std::ios::binary);
#ifdef __linux__
            using std::filesystem::perms;
            if (output) std::filesystem::permissions(temp, perms::owner_read | perms::owner_write, ec);
#endif
            if (!ec) output << payload;
            output.close();
            if (ec || !output || !sakura::util::replace_file_atomic(temp, path, ec)) {
                sakura::util::remove_quiet(temp);
                return fail(resp, 500, "无法保存自动标签配置");
            }
        }
        ok_json(resp, {{"ok", true}, {"hasSaucenaoKey", !key.empty()}, {"hasPixivCookie", !cookie.empty()},
                       {"wd14Url", url}});
        return true;
    }
    if (req.method == "GET" && req.path == "/api/admin/tags/cleanup-plan") {
        std::shared_lock lock(store.mutex());
        static const std::regex collection(R"(^(美图合集.*|pixiv-合集.*|动漫同人合集|游戏同人合集|游戏合集|唯美合集|r18\s*合集|cos合集)$)");
        static const std::unordered_set<std::string> noise{
            "pixiv", "twitter", "x", "wallpaper", "壁纸", "高画质", "美图", "合集", "illustration", "art", "artwork",
            "digital_art", "drawing", "anime", "manga", "1girl", "solo", "looking_at_viewer", "highres", "absurdres",
            "masterpiece", "best quality", "commentary", "commentary_request", "translated", "translation_request",
            "original resolution", "sample", "artist name", "signature", "watermark", "commission"};
        static const std::regex bookmarks(R"(^\d+\s*users入り$)");
        std::unordered_set<std::string> canonical;
        std::unordered_map<std::string, std::string> aliases;
        for (const auto& entry : store.tag_vocab_) canonical.insert(core::to_lower_ascii(entry.key));
        for (const auto& entry : store.tag_vocab_) {
            for (const auto& alias : entry.aliases) {
                const auto key = core::to_lower_ascii(alias);
                if (!key.empty() && !canonical.contains(key) && !noise.contains(key) &&
                    !std::regex_match(key, collection) && !std::regex_match(key, bookmarks))
                    aliases.try_emplace(key, entry.key);
            }
        }
        struct TagStats { std::string name; size_t count = 0; bool folder_only = true; };
        std::unordered_map<std::string, TagStats> stats;
        for (const auto& image : store.images_) {
            auto folders = core::folder_tags(image.folder);
            for (auto& folder : folders) folder = core::to_lower_ascii(std::move(folder));
            for (const auto& tag : image.tags) {
                const auto key = core::to_lower_ascii(tag);
                auto& stat = stats[key];
                if (stat.count++ == 0) stat.name = tag;
                stat.folder_only = stat.folder_only && std::find(folders.begin(), folders.end(), key) != folders.end();
            }
        }
        json suggestions = json::array();
        for (const auto& [key, stat] : stats) {
            if (const auto alias = aliases.find(key); alias != aliases.end())
                suggestions.push_back({{"from", stat.name}, {"to", alias->second}, {"count", stat.count}, {"action", "rename"}});
            else if (!canonical.contains(key) && std::regex_match(key, collection))
                suggestions.push_back({{"from", stat.name}, {"to", ""}, {"count", stat.count}, {"action", "remove"}});
        }
        std::sort(suggestions.begin(), suggestions.end(), [](const json& a, const json& b) { return a["count"] > b["count"]; });
        ok_json(resp, {{"suggestions", std::move(suggestions)}});
        return true;
    }
    constexpr std::string_view vocab_prefix = "/api/admin/tag-vocab/";
    const bool vocab = req.path == "/api/admin/tag-vocab";
    const bool list_batches = req.method == "GET" && req.path == "/api/admin/images/tags/batches";
    const bool batch = req.method == "POST" && req.path == "/api/admin/images/tags/batch";
    const bool rollback = req.method == "POST" && req.path == "/api/admin/images/tags/rollback";
    const bool rename = req.method == "POST" && req.path == "/api/admin/tags/rename";
    const bool enqueue = req.method == "POST" && req.path == "/api/admin/autotag/enqueue";
    const bool decide = req.method == "POST" && req.path == "/api/admin/autotag/decide";
    const bool clear = req.method == "POST" && req.path == "/api/admin/autotag/clear";
    const bool upsert = req.method == "POST" && vocab;
    const bool seed = req.method == "POST" && req.path == "/api/admin/tag-vocab/seed";
    const bool remove = req.method == "DELETE" && req.path.starts_with(vocab_prefix) &&
                        req.path.size() > vocab_prefix.size();
    if (req.method == "GET" && req.path == "/api/admin/autotag/queue") {
        const auto status = req.query_param("status", "all");
        std::shared_lock lock(store.mutex());
        if (store.autotag_queue_corrupt()) return fail(resp, 500, "自动标签队列已损坏");
        json counts = {{"queued", 0}, {"running", 0}, {"ready", 0}, {"unmatched", 0},
                       {"failed", 0}, {"applied", 0}, {"rejected", 0}};
        json items = json::array();
        for (auto task = store.autotag_queue_.rbegin(); task != store.autotag_queue_.rend(); ++task) {
            if (auto count = counts.find(task->status); count != counts.end()) {
                *count = count->get<size_t>() + 1;
            }
            if (!status.empty() && status != "all" && status != task->status) continue;
            const auto* im = store.find_image_locked(task->image_id);
            json item = *task;
            item["image"] = im ? json{{"id", im->id}, {"name", im->file_name()}, {"folder", im->folder},
                                      {"tags", im->tags}, {"visible", im->visible},
                                      {"thumb", "/img/" + im->id + "/480.jpg"}} : json(nullptr);
            item["gone"] = !im;
            items.push_back(std::move(item));
        }
        ok_json(resp, {{"counts", std::move(counts)}, {"items", std::move(items)},
                       {"workerOnline", store.worker_last_seen_epoch_ > 0 &&
                                        epoch_now() - store.worker_last_seen_epoch_ <= 30},
                       {"workerLastSeenUtc", store.worker_last_seen_utc_}});
        return true;
    }
    if (req.method == "GET" && (vocab || list_batches)) {
        std::shared_lock lock(store.mutex());
        if (vocab) {
            if (store.tag_vocab_corrupt()) return fail(resp, 500, "标签词典已损坏");
            ok_json(resp, store.tag_vocab_locked(true));
        } else {
            if (store.tag_batches_corrupt()) return fail(resp, 500, "标签批次记录已损坏");
            json arr = json::array();
            for (auto b = store.tag_batches_.rbegin(); b != store.tag_batches_.rend(); ++b) {
                json entry = *b;
                entry["changedCount"] = b->items.size();
                arr.push_back(std::move(entry));
            }
            ok_json(resp, {{"batches", std::move(arr)}});
        }
        return true;
    }
    if (!batch && !rollback && !upsert && !remove && !rename && !enqueue && !decide && !clear && !seed) return false;

    std::unique_lock lock(store.mutex());
    if (store.scan_running_) return fail(resp, 409, "图库正在重新索引，请稍后重试");
    core::TagWrite write;
    if ((seed || upsert || remove) && store.tag_vocab_corrupt()) return fail(resp, 500, "标签词典已损坏");
    if (seed) {
        std::ifstream input(store.paths().root / "scripts/autotag/seed-vocab.json", std::ios::binary);
        auto& entries = write.vocab.emplace(store.tag_vocab_);
        size_t imported = 0;
        try {
            if (!input) return fail(resp, 500, "无法读取种子词表");
            for (auto entry : json::parse(input).at("entries").get<std::vector<core::TagVocabEntry>>()) {
                const auto key = core::to_lower_ascii(core::normalize_tag(entry.key));
                auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& current) {
                    return core::to_lower_ascii(current.key) == key;
                });
                if (found == entries.end()) imported += core::upsert_tag_vocab(entries, {std::move(entry)});
                else if ((found->zh.empty() && !entry.zh.empty()) || (found->en.empty() && !entry.en.empty())) {
                    if (found->zh.empty()) found->zh = std::move(entry.zh);
                    if (found->en.empty()) found->en = std::move(entry.en);
                    ++imported;
                }
            }
        } catch (const json::exception&) {
            return fail(resp, 500, "种子词表格式错误");
        }
        if (imported) store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"imported", imported}, {"total", store.tag_vocab_.size()}});
        return true;
    }
    if (upsert || remove) {
        auto& entries = write.vocab.emplace(store.tag_vocab_);
        json result = {{"ok", true}};
        if (upsert) {
            const auto body = parse_json_body(req);
            const auto saved = core::upsert_tag_vocab(entries, body.contains("entries")
                ? body.at("entries").get<std::vector<core::TagVocabEntry>>()
                : std::vector<core::TagVocabEntry>{body.get<core::TagVocabEntry>()});
            if (!saved) return fail(resp, 400, "缺少有效的标签词条");
            result["saved"] = saved;
        } else {
            const auto key = core::to_lower_ascii(core::normalize_tag(
                http::url_decode(req.path.substr(vocab_prefix.size()), false)));
            const auto removed = std::erase_if(entries, [&](const auto& entry) {
                return core::to_lower_ascii(entry.key) == key;
            });
            if (!removed) {
                return fail(resp, 404, "标签词条不存在");
            }
            result["removed"] = removed;
        }
        store.commit_tag_write_locked(std::move(write));
        ok_json(resp, std::move(result));
        return true;
    }

    if ((enqueue || decide || clear) && store.autotag_queue_corrupt()) {
        return fail(resp, 500, "自动标签队列已损坏");
    }
    if (!enqueue && !clear && store.tag_batches_corrupt()) return fail(resp, 500, "标签批次记录已损坏");
    const auto body = parse_json_body(req);
    if (rename) {
        const auto from = core::normalize_tag(body.value("from", ""));
        const auto to = core::normalize_tag(body.value("to", ""));
        if (from.empty() || (to.empty() && !body.value("removeFrom", false))) {
            return fail(resp, 400, "缺少有效的来源或目标标签");
        }
        const bool update_vocab = body.value("updateVocab", true);
        if (update_vocab && store.tag_vocab_corrupt()) return fail(resp, 500, "标签词典已损坏");
        const auto source = core::to_lower_ascii(from);
        core::ImageTagEdit edit{{}, {from}, {}};
        if (!to.empty()) edit.add.push_back(to);
        core::TagBatchRecord record;
        for (auto& im : store.images_) {
            if (std::none_of(im.tags.begin(), im.tags.end(), [&](const auto& tag) {
                return core::to_lower_ascii(tag) == source;
            })) continue;
            auto update = core::edit_image_tags(im, edit);
            if (!update.changed()) continue;
            record.items.push_back(std::move(update.delta));
            write.images.push_back(std::move(update));
        }
        if (!core::replace_tag(write.extra_tags.emplace(store.extra_tags_), from, to)) write.extra_tags.reset();
        if (update_vocab) core::rename_tag_vocab(write.vocab.emplace(store.tag_vocab_), from, to);
        const auto changed = write.images.size();
        std::string batch_id;
        if (changed) {
            record.batch_id = batch_id = crypto::random_hex(16);
            record.created_utc = core::now_utc_iso();
            record.source = "rename";
            write.batches.emplace(store.tag_batches_).push_back(std::move(record));
        }
        store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"batchId", batch_id}, {"changed", changed}, {"from", from}, {"to", to}});
        return true;
    }
    if (enqueue) {
        const auto ids = body.value("imageIds", std::vector<std::string>{});
        if (ids.size() > 500) return fail(resp, 400, "每次最多入队 500 张图片");
        const bool by_filter = ids.empty();
        const bool skip_hidden = body.value("skipHidden", by_filter);
        const bool skip_rating = body.value("skipRating", by_filter);
        auto& queue = write.queue.emplace(store.autotag_queue_);
        std::unordered_set<std::string> active;
        for (const auto& task : queue) {
            if (task.status == "queued" || task.status == "running" ||
                (by_filter && (task.status == "ready" || task.status == "unmatched" || task.status == "failed"))) {
                active.insert(task.image_id);
            }
        }
        const auto now = core::now_utc_iso();
        size_t considered = 0;
        size_t queued = 0, skipped_hidden = 0, skipped_rating = 0;
        const auto enqueue_image = [&](const core::ImageItem* im) {
            ++considered;
            if (!im || active.contains(im->id)) return;
            if (skip_hidden && !im->visible) {
                ++skipped_hidden;
                return;
            }
            if (skip_rating && std::any_of(im->tags.begin(), im->tags.end(), core::is_gated_rating)) {
                ++skipped_rating;
                return;
            }
            if (!by_filter) {
                std::erase_if(queue, [&](const auto& task) {
                    return task.image_id == im->id &&
                           (task.status == "failed" || task.status == "unmatched" || task.status == "ready");
                });
            }
            auto& task = queue.emplace_back();
            task.id = crypto::random_hex(8);
            task.image_id = im->id;
            task.status = "queued";
            task.created_utc = task.updated_utc = now;
            active.insert(im->id);
            ++queued;
        };
        if (by_filter) {
            const auto folder = body.value("folder", "");
            const auto folder_prefix = folder + "/";
            const bool only_untagged = body.value("onlyUntagged", false);
            const auto limit = static_cast<size_t>(std::clamp<int64_t>(body.value("limit", int64_t{20}), 1, 200));
            for (const auto& im : store.images_) {
                if (queued == limit) break;
                if (!folder.empty() && im.folder != folder && !im.folder.starts_with(folder_prefix)) continue;
                if (only_untagged) {
                    const auto folder_tags = core::folder_tags(im.folder);
                    if (std::any_of(im.tags.begin(), im.tags.end(), [&](const auto& tag) {
                        const auto key = core::to_lower_ascii(core::normalize_tag(tag));
                        return std::none_of(folder_tags.begin(), folder_tags.end(), [&](const auto& folder_tag) {
                            return core::to_lower_ascii(folder_tag) == key;
                        });
                    })) continue;
                }
                enqueue_image(&im);
            }
        } else {
            for (const auto& id : ids) enqueue_image(store.find_image_locked(id));
        }
        if (queued) store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"queued", queued}, {"skipped", considered - queued},
                       {"skippedHidden", skipped_hidden}, {"skippedRating", skipped_rating}});
        return true;
    }
    if (decide) {
        const auto action = body.value("action", "");
        const bool apply = action == "apply";
        if (!apply && action != "reject") return fail(resp, 400, "无效的自动标签审核操作");
        auto& queue = write.queue.emplace(store.autotag_queue_);
        std::unordered_map<std::string, core::AutotagTask*> tasks;
        for (auto& task : queue) tasks.emplace(task.id, &task);
        std::vector<core::AutotagTask*> processed;
        std::unordered_map<core::ImageItem*, core::ImageTagEdit> edits;
        std::vector<core::TagVocabEntry> vocab_entries;
        const auto now = core::now_utc_iso();
        for (const auto& item : body.at("items").get_ref<const json::array_t&>()) {
            const auto task = tasks.extract(item.at("id").get<std::string>());
            if (task.empty()) continue;
            auto* entry = task.mapped();
            if (apply) {
                if (auto* im = store.find_image_locked(entry->image_id)) {
                    auto& add = edits[im].add;
                    for (const auto* key : {"addTags", "ratingTags"}) {
                        for (const auto& tag : item.value(key, std::vector<std::string>{})) {
                            add.push_back(core::normalize_tag(tag));
                        }
                    }
                }
                if (!store.tag_vocab_corrupt()) {
                    for (auto& vocab_entry : item.value("vocabUpserts", std::vector<core::TagVocabEntry>{})) {
                        vocab_entries.push_back(std::move(vocab_entry));
                    }
                }
            }
            entry->status = apply ? "applied" : "rejected";
            entry->updated_utc = now;
            processed.push_back(entry);
        }
        if (!vocab_entries.empty()) {
            core::upsert_tag_vocab(write.vocab.emplace(store.tag_vocab_), std::move(vocab_entries));
        }
        core::TagBatchRecord record;
        std::unordered_set<std::string> changed_images;
        for (const auto& [im, edit] : edits) {
            auto update = core::edit_image_tags(*im, edit);
            if (!update.changed()) continue;
            changed_images.insert(im->id);
            record.items.push_back(std::move(update.delta));
            write.images.push_back(std::move(update));
        }
        const auto applied_count = write.images.size();
        std::string batch_id;
        if (applied_count) {
            record.batch_id = batch_id = crypto::random_hex(16);
            record.created_utc = now;
            record.source = "autotag";
            for (auto* task : processed) {
                if (changed_images.contains(task->image_id)) task->applied_batch_id = batch_id;
            }
            write.batches.emplace(store.tag_batches_).push_back(std::move(record));
        }
        if (!processed.empty()) store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"action", action}, {"processed", processed.size()},
                       {"appliedCount", applied_count}, {"batchId", batch_id}});
        return true;
    }
    if (clear) {
        const auto task_ids = body.value("taskIds", std::vector<std::string>{});
        const auto statuses = task_ids.empty()
            ? body.value("statuses", std::vector<std::string>{"applied", "rejected", "failed"})
            : std::vector<std::string>{};
        auto& queue = write.queue.emplace(store.autotag_queue_);
        const auto removed = std::erase_if(queue, [&](const auto& task) {
            if (!task_ids.empty()) {
                return task.status != "running" && std::find(task_ids.begin(), task_ids.end(), task.id) != task_ids.end();
            }
            return std::find(statuses.begin(), statuses.end(), task.status) != statuses.end();
        });
        if (removed) store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"removed", removed}});
        return true;
    }
    auto& batches = write.batches.emplace(store.tag_batches_);
    std::string batch_id;
    if (batch) {
        const auto& raw_items = body.at("items").get_ref<const json::array_t&>();
        if (raw_items.empty() || raw_items.size() > 3000) {
            return fail(resp, 400, "每批次必须包含 1 到 3000 项");
        }
        core::TagBatchRecord record{{}, core::now_utc_iso(), body.value("source", "manual"),
                                    body.value("note", ""), false, {}, {}};
        json item_results = json::array();
        std::unordered_set<std::string> seen;
        for (const auto& item : raw_items) {
            const auto& id = item.contains("id") ? item.at("id") : item.at("imageId");
            auto* im = store.find_image_locked(id.get<std::string>());
            if (!im) return fail(resp, 404, "图片不存在");
            if (!seen.insert(im->id).second) return fail(resp, 400, "批次包含重复图片");
            const auto visible = item.contains("visible") && item["visible"].is_boolean()
                ? std::optional<bool>(item["visible"].get<bool>()) : std::nullopt;
            auto update = core::edit_image_tags(*im, {item.value("add", std::vector<std::string>{}),
                                                       item.value("remove", std::vector<std::string>{}), visible});
            const bool changed = update.changed();
            item_results.push_back({{"id", im->id}, {"changed", changed},
                                    {"actuallyAdded", update.delta.added}, {"actuallyRemoved", update.delta.removed},
                                    {"tags", update.tags}});
            if (!changed) continue;
            record.items.push_back(std::move(update.delta));
            write.images.push_back(std::move(update));
        }
        const auto updated = write.images.size();
        if (!record.items.empty()) {
            record.batch_id = batch_id = crypto::random_hex(16);
            batches.push_back(std::move(record));
            store.commit_tag_write_locked(std::move(write));
        }
        ok_json(resp, {{"ok", true}, {"batchId", batch_id}, {"changed", updated},
                       {"requested", raw_items.size()}, {"items", std::move(item_results)}});
        return true;
    } else {
        batch_id = body.at("batchId").get<std::string>();
        auto record = std::find_if(batches.begin(), batches.end(), [&](const auto& b) { return b.batch_id == batch_id; });
        if (record == batches.end()) return fail(resp, 404, "标签批次不存在");
        if (record->rolled_back) return fail(resp, 400, "标签批次已回滚");
        for (const auto& item : record->items) {
            auto* im = store.find_image_locked(item.image_id);
            if (!im) continue;
            core::ImageTagEdit edit{item.removed, item.added, {}};
            const auto protected_tags = core::folder_tags(im->folder);
            std::erase_if(edit.remove, [&](const auto& tag) {
                return std::any_of(protected_tags.begin(), protected_tags.end(), [&](const auto& folder_tag) {
                    return core::to_lower_ascii(folder_tag) == core::to_lower_ascii(core::normalize_tag(tag));
                });
            });
            auto update = core::edit_image_tags(*im, edit);
            if (update.changed()) write.images.push_back(std::move(update));
        }
        record->rolled_back = true;
        record->rolled_back_utc = core::now_utc_iso();
    }
    const auto updated = write.images.size();
    store.commit_tag_write_locked(std::move(write));
    ok_json(resp, {{"ok", true}, {"batchId", batch_id}, {"reverted", updated}});
    return true;
}

} // namespace sakura::api
