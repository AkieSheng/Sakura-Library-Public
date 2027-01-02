#include "autotag_routes.hpp"
#include "admin_routes.hpp"
#include "paths.hpp"
#include "route_common.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <string_view>

namespace sakura::api {
namespace {

namespace fs = std::filesystem;

bool task_blocks_filter_enqueue(const core::AutotagTask& task, std::string_view mode, bool force_retrace = false) {
    if (force_retrace) return task.status == "queued" || task.status == "running";
    return !(mode == "full" && task.mode == "fast" && task.status == "unmatched");
}

bool parse_bool_param(const http::Request& req, const char* name, bool fallback) {
    const auto value = core::to_lower_ascii(req.query_param(name, ""));
    if (value == "true" || value == "1") return true;
    if (value == "false" || value == "0") return false;
    return fallback;
}

size_t parse_enqueue_limit(const json& body, int64_t fallback, int64_t cap) {
    const auto limit = body.find("limit");
    if (limit != body.end() && limit->is_number_integer() && limit->get<int64_t>() <= 0) {
        return static_cast<size_t>(cap);
    }
    return static_cast<size_t>(std::clamp<int64_t>(body.value("limit", fallback), 1, cap));
}

int queue_status_rank(const std::string& status) {
    if (status == "ready") return 0;
    if (status == "running") return 1;
    if (status == "unmatched") return 2;
    if (status == "failed") return 3;
    if (status == "queued") return 4;
    if (status == "applied") return 5;
    if (status == "rejected") return 6;
    return 7;
}

static bool is_http_url(const std::string& url) {
    const auto prefix = core::to_lower_ascii(url.substr(0, 8));
    return prefix.starts_with("http://") || prefix.starts_with("https://");
}

bool autotag_auto_apply_enabled(const json& config) {
    const auto value = config.find("autoApplyHighConf");
    return value != config.end() && value->is_boolean() && value->get<bool>();
}

std::mutex g_autotag_config_mutex;

bool read_autotag_auto_apply(const core::Store& store) {
    std::lock_guard lock(g_autotag_config_mutex);
    std::ifstream input(store.paths().data_dir / ".autotag-secrets.json", std::ios::binary);
    return input && autotag_auto_apply_enabled(json::parse(input, nullptr, false));
}

static bool recover_stale_running_locked(core::Store& store, int64_t now_epoch) {
    bool recovered = false;
    for (auto& task : store.autotag_queue_) {
        if (task.status == "running" && (task.claimed_epoch <= 0 || now_epoch - task.claimed_epoch >= 300)) {
            task.status = "queued";
            task.claimed_epoch = 0;
            task.updated_utc = core::now_utc_iso();
            recovered = true;
        }
    }
    return recovered;
}

std::string suggested_folder_locked(const core::Store& store, const core::AutotagTask& task,
                                    const core::ImageItem& image) {
    if (task.suggested_tags.empty()) return {};
    const auto folder = core::to_lower_ascii(image.folder);
    std::unordered_set<std::string> tags;
    for (const auto& tag : task.suggested_tags) {
        tags.insert(core::to_lower_ascii(core::normalize_tag(tag)));
    }
    const auto matches = [&](const std::string& key) {
        const auto lower = core::to_lower_ascii(key);
        return !lower.empty() && lower != folder && tags.contains(lower);
    };
    for (const auto& entry : task.suggested_vocab) {
        if (!entry.contains("category") || entry["category"] != "work") continue;
        const auto key = entry.find("key");
        if (key == entry.end() || !key->is_string()) continue;
        auto canonical = core::normalize_tag(key->get_ref<const std::string&>());
        if (matches(canonical)) return canonical;
    }
    for (const auto& entry : store.tag_vocab_) {
        if (entry.category == "work" && matches(entry.key)) return entry.key;
    }
    return {};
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
    if (!is_direct_loopback(req)) {
        return false;
    }
    return worker_token_ok(store, req);
}

bool autotag_worker_routes(core::Store& store, const http::Request& req,
                           http::Response& resp, bool is_admin_csrf_ok) {
    const bool claim = req.path == "/api/admin/autotag/worker/claim";
    if (req.method != "POST" || (!claim && req.path != "/api/admin/autotag/worker/report")) return false;
    if (!is_admin_csrf_ok && !worker_token_ok(store, req)) return fail_json(resp, 401, "未授权的 Worker 请求");

    std::unique_lock lock(store.mutex());
    const auto now = core::now_utc_iso();
    const auto now_epoch = unix_now();
    store.worker_last_seen_utc_ = now;
    store.worker_last_seen_epoch_ = now_epoch;
    if (store.autotag_queue_corrupt()) return fail_json(resp, 500, "自动标签队列已损坏");
    const auto body = parse_json_body(req);
    auto& queue = store.autotag_queue_;
    if (claim) {
        const auto limit = static_cast<size_t>(std::clamp(body.value("limit", 5), 1, 50));
        const bool recovered = recover_stale_running_locked(store, now_epoch);
        json items = json::array();
        for (auto& task : queue) {
            if (items.size() == limit) break;
            if (task.status != "queued") continue;
            const auto* im = store.find_image_locked(task.image_id);
            if (!im) continue;
            task.status = "running";
            task.claimed_epoch = now_epoch;
            task.updated_utc = now;
            items.push_back({{"taskId", task.id}, {"imageId", im->id}, {"name", im->file_name()},
                             {"folder", im->folder}, {"existingTags", im->tags}, {"visible", im->visible},
                             {"mode", task.mode}, {"path", im->path},
                             {"thumbUrl", "/img/" + im->id + "/480.jpg"}});
        }
        if (recovered || !items.empty()) store.save_autotag_queue_locked();
        ok_json(resp, {{"ok", true}, {"items", std::move(items)}});
        return true;
    }

    struct WorkerReport {
        core::AutotagTask task;
        bool ai_hint;
    };
    std::vector<WorkerReport> reports;
    for (const auto& item : body.at("items").get_ref<const json::array_t&>()) {
        const auto tid = item.value("taskId", "");
        if (tid.empty()) continue;
        auto report = item.get<core::AutotagTask>();
        report.id = tid;
        report.artist = core::normalize_tag(item.value("artist", ""));
        const auto& status = report.status;
        if (status != "ready" && status != "unmatched" && status != "failed" && status != "queued") {
            return fail_json(resp, 400, "无效的 Worker 任务状态");
        }
        if (!report.source_url.empty() && !is_http_url(report.source_url)) report.source_url.clear();
        const auto hint = item.find("aiHint");
        const bool ai_hint = hint != item.end() && hint->is_boolean() && hint->get<bool>();
        reports.push_back({std::move(report), ai_hint});
    }
    const bool auto_apply = !store.scan_running_ && !store.tag_batches_corrupt() &&
                            !store.tag_vocab_corrupt() && read_autotag_auto_apply(store);
    core::TagWrite write;
    auto& next_queue = write.queue.emplace(queue);
    std::unordered_set<core::AutotagTask*> reported_tasks;
    size_t updated = 0;
    for (auto& [report, ai_hint] : reports) {
        auto task = std::find_if(next_queue.begin(), next_queue.end(), [&](const auto& t) { return t.id == report.id; });
        if (task == next_queue.end() || task->status != "running") continue;
        report.image_id = task->image_id;
        report.created_utc = task->created_utc;
        report.applied_batch_id = task->applied_batch_id;
        report.mode = task->mode;
        report.claimed_epoch = 0;
        report.updated_utc = now;
        *task = std::move(report);
        if (task->mode != "fast" && (task->status == "ready" || task->status == "unmatched")) {
            if (auto* im = store.find_image_locked(task->image_id)) {
                write.checked_images.emplace_back(im, now);
            }
        }
        if (auto_apply && !ai_hint) reported_tasks.insert(&*task);
        ++updated;
    }
    if (!reported_tasks.empty()) {
        std::unordered_map<core::ImageItem*, core::ImageTagEdit> edits;
        std::vector<core::AutotagTask*> applied_tasks;
        core::TagBatchRecord record;
        record.batch_id = crypto::random_hex(16);
        record.created_utc = now;
        record.source = "autotag-auto";
        for (auto& task : next_queue) {
            if (!reported_tasks.contains(&task) || task.status != "ready" || !(task.similarity >= 95.0) ||
                task.engine == "local-ai" || task.source_url.empty() || !is_http_url(task.source_url) ||
                !task.rating_suggestion.empty() || task.suggested_tags.empty() ||
                std::any_of(task.suggested_tags.begin(), task.suggested_tags.end(),
                            core::is_display_category_tag)) continue;
            auto* im = store.find_image_locked(task.image_id);
            if (!im || std::any_of(im->tags.begin(), im->tags.end(), core::is_display_category_tag)) continue;
            const auto tags = store.expand_implies_locked(task.suggested_tags);
            if (tags.empty() || std::any_of(tags.begin(), tags.end(), core::is_display_category_tag)) continue;
            auto& add = edits[im].add;
            add.insert(add.end(), tags.begin(), tags.end());
            write.sources.push_back({im, task.source_url, task.pixiv_id, task.danbooru_id, task.artist});
            task.status = "applied";
            applied_tasks.push_back(&task);
        }
        std::unordered_set<std::string> changed_images;
        for (const auto& [im, edit] : edits) {
            auto update = store.build_tag_update_locked(*im, edit, false);
            if (!update.changed()) continue;
            changed_images.insert(im->id);
            record.items.push_back(std::move(update.delta));
            write.images.push_back(std::move(update));
        }
        if (!record.items.empty()) {
            for (auto* task : applied_tasks) {
                if (changed_images.contains(task->image_id)) task->applied_batch_id = record.batch_id;
            }
            write.batches.emplace(store.tag_batches_).push_back(std::move(record));
        }
    }
    if (updated) store.commit_tag_write_locked(std::move(write));
    ok_json(resp, {{"ok", true}, {"updated", updated}});
    return true;
}

namespace {

bool handle_autotag_config_and_vocab(core::Store& store, const http::Request& req, http::Response& resp) {
    if (req.path == "/api/admin/autotag/config" && (req.method == "GET" || req.method == "POST")) {
        std::lock_guard lock(g_autotag_config_mutex);
        const auto path = store.paths().data_dir / ".autotag-secrets.json";
        json config = json::object();
        std::error_code ec;
        if (std::ifstream input(path, std::ios::binary); input) {
            config = json::parse(input, nullptr, false);
            if (!config.is_object()) return fail_json(resp, 500, "无法读取自动标签配置");
        } else if (std::filesystem::exists(path, ec) || ec) {
            return fail_json(resp, 500, "无法读取自动标签配置");
        }
        for (const auto* field : {"SAUCENAO_API_KEY", "saucenaoApiKey", "sauceNaoApiKey",
                                  "PIXIV_COOKIE", "pixivCookie", "wd14Url", "hfToken"}) {
            if (config.contains(field) && !config[field].is_string()) return fail_json(resp, 500, "自动标签配置格式错误");
        }
        std::vector<uint8_t> data_key;
        std::string key = config.value("SAUCENAO_API_KEY", config.value("saucenaoApiKey", config.value("sauceNaoApiKey", "")));
        std::string cookie = config.value("PIXIV_COOKIE", config.value("pixivCookie", ""));
        std::string hf_tok = config.value("hfToken", "");
        try {
            {
                std::shared_lock lk(store.mutex());
                data_key = store.data_key();
            }
            if (data_key.empty()) data_key = crypto::resolve_or_init_data_key(store.paths().data_dir);
            key = crypto::decrypt_field_at_rest(data_key, key);
            cookie = crypto::decrypt_field_at_rest(data_key, cookie);
            hf_tok = crypto::decrypt_field_at_rest(data_key, hf_tok);
        } catch (const std::exception&) {
            return fail_json(resp, 500, "无法解密自动标签凭据");
        }
        auto url = config.value("wd14Url", "");
        auto auto_apply = autotag_auto_apply_enabled(config);
        if (req.method == "POST") {
            const auto body = parse_json_body(req);
            if (const auto value = body.find("autoApplyHighConf"); value != body.end()) {
                if (!value->is_boolean()) return fail_json(resp, 400, "autoApplyHighConf 必须是布尔值");
                auto_apply = value->get<bool>();
            }
            const auto update_secret = [&](std::string& secret, const char* field, const char* clear_field) {
                auto value = body.value(field, "");
                if (body.value(clear_field, false)) secret.clear();
                else if (!value.empty()) secret = std::move(value);
            };
            update_secret(key, "saucenaoApiKey", "clearSaucenaoKey");
            update_secret(cookie, "pixivCookie", "clearPixivCookie");
            url = body.value("wd14Url", url);
            if (!url.empty() && !is_http_url(url))
                return fail_json(resp, 400, "wd14Url 必须以 http:// 或 https:// 开头");
            json saved = {
                {"saucenaoApiKey", crypto::encrypt_field_at_rest(data_key, key)},
                {"pixivCookie", crypto::encrypt_field_at_rest(data_key, cookie)},
                {"wd14Url", url},
                {"autoApplyHighConf", auto_apply},
            };
            if (!hf_tok.empty()) saved["hfToken"] = crypto::encrypt_field_at_rest(data_key, hf_tok);
            const auto payload = saved.dump();
            try {
                core::write_file_atomic(path, payload, true);
            } catch (const std::exception&) {
                return fail_json(resp, 500, "无法保存自动标签配置");
            }
        }
        ok_json(resp, {{"ok", true}, {"hasSaucenaoKey", !key.empty()}, {"hasPixivCookie", !cookie.empty()},
                       {"wd14Url", url}, {"autoApplyHighConf", auto_apply}});
        return true;
    }
    constexpr std::string_view vocab_prefix = "/api/admin/tag-vocab/";
    const bool vocab = req.path == "/api/admin/tag-vocab";
    const bool upsert = req.method == "POST" && vocab;
    const bool seed = req.method == "POST" && req.path == "/api/admin/tag-vocab/seed";
    const bool remove = req.method == "DELETE" && req.path.starts_with(vocab_prefix) &&
                        req.path.size() > vocab_prefix.size();
    if (req.method == "GET" && vocab) {
        std::shared_lock lock(store.mutex());
        if (store.tag_vocab_corrupt()) return fail_json(resp, 500, "标签词典已损坏");
        ok_json(resp, store.tag_vocab_locked(true));
        return true;
    }
    if (!seed && !upsert && !remove) return false;
    std::unique_lock lock(store.mutex());
    if (store.scan_running_) return fail_json(resp, 409, "图库正在重新索引，请稍后重试");
    if (store.tag_vocab_corrupt()) return fail_json(resp, 500, "标签词典已损坏");
    core::TagWrite write;
    if (seed) {
        std::ifstream input(store.paths().root / "scripts/autotag/seed-vocab.json", std::ios::binary);
        auto& entries = write.vocab.emplace(store.tag_vocab_);
        size_t imported = 0;
        try {
            if (!input) return fail_json(resp, 500, "无法读取种子词表");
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
            return fail_json(resp, 500, "种子词表格式错误");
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
            if (!saved) return fail_json(resp, 400, "缺少有效的标签词条");
            result["saved"] = saved;
        } else {
            const auto key = core::to_lower_ascii(core::normalize_tag(req.path.substr(vocab_prefix.size())));
            const auto removed = std::erase_if(entries, [&](const auto& entry) {
                return core::to_lower_ascii(entry.key) == key;
            });
            if (!removed) {
                return fail_json(resp, 404, "标签词条不存在");
            }
            result["removed"] = removed;
        }
        store.commit_tag_write_locked(std::move(write));
        ok_json(resp, std::move(result));
        return true;
    }
    return false;
}

bool handle_autotag_queue(core::Store& store, const http::Request& req, http::Response& resp) {
    if (req.method == "GET" && req.path == "/api/admin/autotag/folders") {
        const auto mode = req.query_param("mode", "full");
        if (mode != "fast" && mode != "full") return fail_json(resp, 400, "mode 必须是 fast 或 full");
        const bool only_untagged = parse_bool_param(req, "onlyUntagged", false);
        const bool skip_hidden = parse_bool_param(req, "skipHidden", true);
        const bool skip_rating = parse_bool_param(req, "skipRating", true);
        const bool force_retrace = parse_bool_param(req, "forceRetrace", false);

        std::shared_lock lock(store.mutex());
        if (store.autotag_queue_corrupt()) return fail_json(resp, 500, "自动标签队列已损坏");
        std::unordered_set<std::string> blocked, in_queue_ids, ready_ids;
        for (const auto& task : store.autotag_queue_) {
            if (task_blocks_filter_enqueue(task, mode, force_retrace)) blocked.insert(task.image_id);
            if (task.status == "queued" || task.status == "running") in_queue_ids.insert(task.image_id);
            if (task.status == "ready") ready_ids.insert(task.image_id);
        }

        struct FolderStat {
            size_t total = 0;
            size_t pending = 0;
            size_t in_queue = 0;
            size_t ready = 0;
            size_t checked = 0;
        };
        std::map<std::string, FolderStat> folder_stats;
        size_t total_pending = 0, total_in_queue = 0, total_ready = 0;
        for (const auto& im : store.images_) {
            auto& stat = folder_stats[im.folder];
            const bool checked = !im.autotag_checked_utc.empty();
            ++stat.total;
            if (checked) ++stat.checked;
            if (in_queue_ids.contains(im.id)) {
                ++stat.in_queue;
                ++total_in_queue;
            }
            if (ready_ids.contains(im.id)) {
                ++stat.ready;
                ++total_ready;
            }

            if (only_untagged && !store.image_is_untagged_locked(im)) continue;
            if (blocked.contains(im.id)) continue;
            if (skip_hidden && !im.visible) continue;
            if (skip_rating && std::any_of(im.tags.begin(), im.tags.end(), core::is_gated_rating)) continue;
            if (!force_retrace && checked) continue;
            ++stat.pending;
            ++total_pending;
        }

        json folders = json::array();
        for (const auto& [name, stat] : folder_stats) {
            if (name.empty()) continue;
            folders.push_back({{"name", name}, {"total", stat.total}, {"pending", stat.pending},
                               {"inQueue", stat.in_queue}, {"ready", stat.ready}, {"checked", stat.checked}});
        }
        ok_json(resp, {{"totalImages", store.images_.size()}, {"totalPending", total_pending},
                       {"totalInQueue", total_in_queue}, {"totalReady", total_ready},
                       {"maxEnqueueLimit", 5000}, {"folders", std::move(folders)}});
        return true;
    }
    if (req.method == "GET" && req.path == "/api/admin/autotag/queue") {
        const auto status = req.query_param("status", "all");
        std::unique_lock lock(store.mutex());
        if (store.autotag_queue_corrupt()) return fail_json(resp, 500, "自动标签队列已损坏");
        const auto now_epoch = unix_now();
        if (recover_stale_running_locked(store, now_epoch)) store.save_autotag_queue_locked();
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
            item["suggestedFolder"] = im ? suggested_folder_locked(store, *task, *im) : std::string{};
            items.push_back(std::move(item));
        }
        if (status.empty() || status == "all") {
            auto& entries = items.get_ref<json::array_t&>();
            std::stable_sort(entries.begin(), entries.end(), [](const json& a, const json& b) {
                return queue_status_rank(a["status"].get_ref<const std::string&>()) <
                       queue_status_rank(b["status"].get_ref<const std::string&>());
            });
        }
        ok_json(resp, {{"counts", std::move(counts)}, {"items", std::move(items)},
                       {"workerOnline", store.worker_last_seen_epoch_ > 0 &&
                                        now_epoch - store.worker_last_seen_epoch_ <= 30},
                       {"workerLastSeenUtc", store.worker_last_seen_utc_}});
        return true;
    }
    const bool enqueue = req.method == "POST" && req.path == "/api/admin/autotag/enqueue";
    const bool decide = req.method == "POST" && req.path == "/api/admin/autotag/decide";
    const bool clear = req.method == "POST" && req.path == "/api/admin/autotag/clear";
    if (!enqueue && !decide && !clear) return false;
    std::unique_lock lock(store.mutex());
    if (store.scan_running_) return fail_json(resp, 409, "图库正在重新索引，请稍后重试");
    if (store.autotag_queue_corrupt()) return fail_json(resp, 500, "自动标签队列已损坏");
    if (decide && store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
    core::TagWrite write;
    const auto body = parse_json_body(req);
    if (enqueue) {
        auto ids = body.value("imageIds", std::vector<std::string>{});
        if (ids.size() > 2000) return fail_json(resp, 400, "每次最多入队 2000 张图片");
        const bool by_filter = ids.empty();
        const auto filter = body.find("filter");
        const bool use_admin_filter = by_filter && filter != body.end() && filter->is_object();
        const size_t filter_limit = use_admin_filter ? parse_enqueue_limit(body, 200, 5000) : 0;
        if (use_admin_filter) {
            ids = store.matching_image_ids_locked(parse_admin_filter(*filter));
        }
        const auto mode_field = body.find("mode");
        if (mode_field != body.end() && !mode_field->is_string()) return fail_json(resp, 400, "mode 必须是 fast 或 full");
        const auto mode = body.value("mode", "full");
        if (mode != "fast" && mode != "full") return fail_json(resp, 400, "mode 必须是 fast 或 full");
        const bool force_retrace = body.value("forceRetrace", false);
        const bool skip_hidden = body.value("skipHidden", by_filter);
        const bool skip_rating = body.value("skipRating", by_filter);
        const bool only_untagged = by_filter && body.value("onlyUntagged", false);
        auto& queue = write.queue.emplace(store.autotag_queue_);
        std::unordered_set<std::string> active;
        const auto blocks_enqueue = [&](const core::AutotagTask& task) {
            if (by_filter) return task_blocks_filter_enqueue(task, mode, force_retrace);
            return task.status == "queued" || task.status == "running";
        };
        for (const auto& task : queue) {
            if (blocks_enqueue(task)) active.insert(task.image_id);
        }
        const auto now = core::now_utc_iso();
        size_t considered = 0;
        size_t queued = 0, skipped_hidden = 0, skipped_rating = 0;
        const auto enqueue_image = [&](const core::ImageItem* im) {
            if (im && only_untagged && !store.image_is_untagged_locked(*im)) return;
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
            if (by_filter && !force_retrace && !im->autotag_checked_utc.empty()) return;
            if (!by_filter || mode == "full" || force_retrace) {
                std::erase_if(queue, [&](const auto& task) {
                    return task.image_id == im->id && !blocks_enqueue(task);
                });
            }
            auto& task = queue.emplace_back();
            task.id = crypto::random_hex(8);
            task.image_id = im->id;
            task.status = "queued";
            task.mode = mode;
            task.created_utc = task.updated_utc = now;
            active.insert(im->id);
            ++queued;
        };
        if (by_filter && !use_admin_filter) {
            const auto folder = body.value("folder", "");
            const auto folder_prefix = folder + "/";
            const auto limit = parse_enqueue_limit(body, 50, 5000);
            for (const auto& im : store.images_) {
                if (queued == limit) break;
                if (!folder.empty() && im.folder != folder && !im.folder.starts_with(folder_prefix)) continue;
                enqueue_image(&im);
            }
        } else {
            for (const auto& id : ids) {
                if (use_admin_filter && queued == filter_limit) break;
                enqueue_image(store.find_image_locked(id));
            }
        }
        if (queued) store.commit_tag_write_locked(std::move(write));
        ok_json(resp, {{"ok", true}, {"queued", queued}, {"skipped", considered - queued},
                       {"skippedHidden", skipped_hidden}, {"skippedRating", skipped_rating}});
        return true;
    }
    if (decide) {
        const auto action = body.value("action", "");
        const bool apply = action == "apply";
        if (!apply && action != "reject") return fail_json(resp, 400, "无效的自动标签审核操作");
        auto& queue = write.queue.emplace(store.autotag_queue_);
        std::unordered_map<std::string, core::AutotagTask*> tasks;
        for (auto& task : queue) tasks.emplace(task.id, &task);
        std::vector<core::AutotagTask*> processed;
        std::unordered_map<core::ImageItem*, core::ImageTagEdit> edits;
        std::vector<core::TagVocabEntry> vocab_entries;
        std::vector<std::pair<core::ImageItem*, std::string>> moves;
        json move_errors = json::array();
        const auto suggested_artist = [](const json& entries) -> std::string {
            for (const auto& entry : entries) {
                if (entry.contains("category") && entry["category"] == "artist") return entry.value("key", "");
            }
            return {};
        };
        const auto now = core::now_utc_iso();
        for (const auto& item : body.at("items").get_ref<const json::array_t&>()) {
            const auto item_vocab = apply ? item.find("vocabUpserts") : item.end();
            if (item_vocab != item.end() && !item_vocab->is_null() && !item_vocab->is_array()) {
                return fail_json(resp, 400, "无效的词典数据");
            }
            const auto task = tasks.extract(item.at("id").get<std::string>());
            if (task.empty()) continue;
            auto* entry = task.mapped();
            // 严格校验任务状态机，阻止重复采纳/拒绝或覆盖正在执行中的任务。
            if (apply ? (entry->status != "ready")
                      : (entry->status == "applied" || entry->status == "rejected" || entry->status == "running")) {
                continue;
            }
            auto* im = store.find_image_locked(entry->image_id);
            if (im) write.checked_images.emplace_back(im, now);
            if (apply) {
                if (im) {
                    auto& add = edits[im].add;
                    for (const auto* key : {"addTags", "ratingTags"}) {
                        for (const auto& tag : item.value(key, std::vector<std::string>{})) {
                            add.push_back(core::normalize_tag(tag));
                        }
                    }
                    auto artist = core::normalize_tag(item.value("artist", ""));
                    if (artist.empty()) artist = core::normalize_tag(entry->artist);
                    if (artist.empty() && item_vocab != item.end())
                        artist = core::normalize_tag(suggested_artist(*item_vocab));
                    if (artist.empty()) artist = core::normalize_tag(suggested_artist(entry->suggested_vocab));
                    write.sources.push_back({im, is_http_url(entry->source_url) ? entry->source_url : std::string{},
                                             entry->pixiv_id, entry->danbooru_id, std::move(artist)});
                    const auto folder = item.find("targetFolder");
                    if (folder != item.end() && folder->is_string() && !folder->get_ref<const std::string&>().empty()) {
                        auto target = normalize_target_folder(folder->get<std::string>());
                        if (!target || target->empty()) {
                            move_errors.push_back({{"id", im->id}, {"error", "目标文件夹名不合法"}});
                        } else {
                            moves.emplace_back(im, std::move(*target));
                        }
                    }
                }
                if (!store.tag_vocab_corrupt() && item_vocab != item.end() && !item_vocab->is_null()) {
                    for (auto& vocab_entry : item_vocab->get<std::vector<core::TagVocabEntry>>()) {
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
        struct MoveRollback {
            core::ImageItem* im;
            std::string path, folder;
            std::vector<std::string> extra_folders, tags;
        };
        std::vector<MoveRollback> rollbacks;
        std::vector<json> move_logs;
        size_t moved_count = 0;
        for (const auto& [im, target] : moves) {
            if (im->folder == target) continue;
            MoveRollback rb{im, im->path, im->folder, im->extra_folders, im->tags};
            json move_log;
            std::string move_err;
            if (move_image_locked(store, *im, target, {}, move_log, move_err)) {
                rollbacks.push_back(std::move(rb));
                ++moved_count;
            } else {
                move_errors.push_back({{"id", im->id}, {"error", std::move(move_err)}});
            }
            move_logs.push_back(std::move(move_log));
        }
        if (moved_count) {
            store.rebuild_index_map_locked();
            write.bump_revision = true;
        }
        const auto* vocab_ptr = write.vocab ? &*write.vocab : nullptr;
        core::TagBatchRecord record;
        std::unordered_set<std::string> changed_images;
        for (const auto& [im, edit] : edits) {
            auto update = store.build_tag_update_locked(*im, edit, true, vocab_ptr);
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
        if (!processed.empty()) {
            try {
                store.commit_tag_write_locked(std::move(write));
            } catch (...) {
                // 持久化失败时逆序迁回已移动的物理文件，仅在文件确实迁回成功时还原内存路径，防止磁盘/索引撕裂。
                for (auto it = rollbacks.rbegin(); it != rollbacks.rend(); ++it) {
                    const auto cur = store.paths().source_root / path_from_utf8(it->im->path);
                    const auto orig = store.paths().source_root / path_from_utf8(it->path);
                    bool restored_file = (cur == orig);
                    std::error_code ec;
                    if (!restored_file && fs::is_regular_file(cur, ec)) {
                        fs::create_directories(orig.parent_path(), ec);
                        fs::rename(cur, orig, ec);
                        if (!ec) {
                            restored_file = true;
                        } else {
                            // 跨文件系统或 Windows 覆盖失败时退回 copy + remove
                            std::error_code cp_ec, rm_ec;
                            if (!fs::exists(fs::symlink_status(orig, cp_ec))) {
                                fs::copy_file(cur, orig, fs::copy_options::none, cp_ec);
                                if (!cp_ec) {
                                    fs::remove(cur, rm_ec);
                                    if (!rm_ec) restored_file = true;
                                    else sakura::util::remove_quiet(orig);
                                }
                            }
                        }
                    }
                    if (restored_file) {
                        it->im->path = std::move(it->path);
                        it->im->folder = std::move(it->folder);
                        it->im->extra_folders = std::move(it->extra_folders);
                        it->im->tags = std::move(it->tags);
                    } else {
                        sakura::util::log_error("autotag-rollback", "failed to move file back: " + it->im->id);
                    }
                }
                if (!rollbacks.empty()) store.rebuild_index_map_locked();
                throw;
            }
        }
        if (!move_logs.empty()) store.append_move_logs_locked(move_logs);
        json result = {{"ok", true}, {"action", action}, {"processed", processed.size()},
                       {"appliedCount", applied_count}, {"batchId", batch_id}};
        if (moved_count || !move_errors.empty()) {
            result["moved"] = moved_count;
            result["moveErrors"] = std::move(move_errors);
        }
        ok_json(resp, std::move(result));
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
    return false;
}

bool handle_tag_batches(core::Store& store, const http::Request& req, http::Response& resp) {
    const bool list_batches = req.method == "GET" && req.path == "/api/admin/images/tags/batches";
    const bool batch = req.method == "POST" && req.path == "/api/admin/images/tags/batch";
    const bool rollback = req.method == "POST" && req.path == "/api/admin/images/tags/rollback";
    if (list_batches) {
        std::shared_lock lock(store.mutex());
        if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
        json arr = json::array();
        for (auto b = store.tag_batches_.rbegin(); b != store.tag_batches_.rend(); ++b) {
            json entry = *b;
            entry["changedCount"] = b->items.size();
            arr.push_back(std::move(entry));
        }
        ok_json(resp, {{"batches", std::move(arr)}});
        return true;
    }
    if (!batch && !rollback) return false;
    std::unique_lock lock(store.mutex());
    if (store.scan_running_) return fail_json(resp, 409, "图库正在重新索引，请稍后重试");
    if (store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
    core::TagWrite write;
    const auto body = parse_json_body(req);
    auto& batches = write.batches.emplace(store.tag_batches_);
    std::string batch_id;
    if (batch) {
        const auto& raw_items = body.at("items").get_ref<const json::array_t&>();
        if (raw_items.empty() || raw_items.size() > 3000) {
            return fail_json(resp, 400, "每批次必须包含 1 到 3000 项");
        }
        core::TagBatchRecord record{{}, core::now_utc_iso(), body.value("source", "manual"),
                                    body.value("note", ""), false, {}, {}};
        json item_results = json::array();
        std::unordered_set<std::string> seen;
        for (const auto& item : raw_items) {
            const auto& id = item.contains("id") ? item.at("id") : item.at("imageId");
            auto* im = store.find_image_locked(id.get<std::string>());
            if (!im) return fail_json(resp, 404, "图片不存在");
            if (!seen.insert(im->id).second) return fail_json(resp, 400, "批次包含重复图片");
            const auto visible = item.contains("visible") && item["visible"].is_boolean()
                ? std::optional<bool>(item["visible"].get<bool>()) : std::nullopt;
            const core::ImageTagEdit edit{item.value("add", std::vector<std::string>{}),
                                          item.value("remove", std::vector<std::string>{}), visible};
            auto update = store.build_tag_update_locked(*im, edit, true);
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
        if (record == batches.end()) return fail_json(resp, 404, "标签批次不存在");
        if (record->rolled_back) return fail_json(resp, 400, "标签批次已回滚");
        for (const auto& item : record->items) {
            auto* im = store.find_image_locked(item.image_id);
            if (!im) continue;
            core::ImageTagEdit edit{item.removed, item.added, item.visible_before};
            const auto protected_tags = store.folder_tags_for_locked(im->folder);
            std::erase_if(edit.remove, [&](const auto& tag) {
                const auto key = core::to_lower_ascii(core::normalize_tag(tag));
                const auto canonical_key = core::to_lower_ascii(store.canonicalize_tag_locked(tag));
                return std::any_of(protected_tags.begin(), protected_tags.end(), [&](const auto& folder_tag) {
                    const auto folder_key = core::to_lower_ascii(folder_tag);
                    return folder_key == key || folder_key == canonical_key;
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

bool handle_tag_cleanup_and_maintenance(core::Store& store, const http::Request& req, http::Response& resp) {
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
        struct TagStats { std::string name; size_t count = 0; };
        std::unordered_map<std::string, TagStats> stats;
        for (const auto& image : store.images_) {
            for (const auto& tag : image.tags) {
                const auto key = core::to_lower_ascii(tag);
                auto& stat = stats[key];
                if (stat.count++ == 0) stat.name = tag;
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
    const bool rename = req.method == "POST" && req.path == "/api/admin/tags/rename";
    const bool strip_notag = req.method == "POST" && req.path == "/api/admin/tags/strip-notag-folders";
    const bool backfill_implies = req.method == "POST" && req.path == "/api/admin/tags/backfill-implies";
    if (!rename && !strip_notag && !backfill_implies) return false;
    std::unique_lock lock(store.mutex());
    if (store.scan_running_) return fail_json(resp, 409, "图库正在重新索引，请稍后重试");
    if (rename && store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
    core::TagWrite write;
    const auto body = parse_json_body(req);
    if (strip_notag || backfill_implies) {
        if (backfill_implies && store.tag_vocab_corrupt()) return fail_json(resp, 500, "标签词典已损坏");
        const bool dry_run = body.value("dryRun", true);
        if (!dry_run && store.tag_batches_corrupt()) return fail_json(resp, 500, "标签批次记录已损坏");
        std::unordered_set<std::string> no_tag_folders;
        if (strip_notag) {
            for (const auto& folder : store.no_tag_folders_) no_tag_folders.insert(core::to_lower_ascii(folder));
        }
        core::TagBatchRecord record;
        size_t affected = 0, tag_count = 0;
        json sample = json::array();
        for (auto& im : store.images_) {
            core::ImageTagEdit edit;
            if (strip_notag) {
                for (const auto& tag : im.tags) {
                    if (no_tag_folders.contains(core::to_lower_ascii(tag))) edit.remove.push_back(tag);
                }
            } else {
                std::unordered_set<std::string> existing;
                for (const auto& tag : im.tags) {
                    existing.insert(core::to_lower_ascii(tag));
                    existing.insert(core::to_lower_ascii(store.canonicalize_tag_locked(tag)));
                }
                for (auto& tag : store.expand_implies_locked(im.tags)) {
                    if (!existing.contains(core::to_lower_ascii(tag))) edit.add.push_back(std::move(tag));
                }
            }
            if (edit.add.empty() && edit.remove.empty()) continue;
            auto update = store.build_tag_update_locked(im, edit, false);
            const auto count = strip_notag ? update.delta.removed.size() : update.delta.added.size();
            if (!count) continue;
            ++affected;
            tag_count += count;
            if (dry_run) {
                if (backfill_implies && sample.size() < 20) {
                    sample.push_back({{"id", im.id}, {"add", std::move(update.delta.added)}});
                }
            } else {
                record.items.push_back(std::move(update.delta));
                write.images.push_back(std::move(update));
            }
        }
        json result = {{"ok", true}, {"dryRun", dry_run}, {strip_notag ? "removedCount" : "addedCount", tag_count}};
        if (dry_run) {
            result["affectedImages"] = affected;
            if (strip_notag) {
                result["tags"] = store.no_tag_folders_;
            } else {
                result["sample"] = std::move(sample);
            }
        } else {
            std::string batch_id;
            if (affected) {
                record.batch_id = batch_id = crypto::random_hex(16);
                record.created_utc = core::now_utc_iso();
                record.source = strip_notag ? "strip-notag" : "implies-backfill";
                write.batches.emplace(store.tag_batches_).push_back(std::move(record));
                store.commit_tag_write_locked(std::move(write));
            }
            result["batchId"] = batch_id;
            result["changed"] = affected;
        }
        ok_json(resp, std::move(result));
        return true;
    }
    if (rename) {
        const auto from = core::normalize_tag(body.value("from", ""));
        const auto to = core::normalize_tag(body.value("to", ""));
        if (from.empty() || (to.empty() && !body.value("removeFrom", false))) {
            return fail_json(resp, 400, "缺少有效的来源或目标标签");
        }
        const bool update_vocab = body.value("updateVocab", true);
        if (update_vocab && store.tag_vocab_corrupt()) return fail_json(resp, 500, "标签词典已损坏");
        const auto source = core::to_lower_ascii(from);
        // 保留字面来源标签 from 不经别名规范化，仅对目标标签 to 做规范化与蕴含展开，防止别名改名误删主词条。
        core::ImageTagEdit edit{{}, {from}, {}};
        if (!to.empty()) {
            const std::string canon_to = store.canonicalize_tag_locked(to);
            for (const auto& expanded : store.expand_implies_locked({canon_to})) {
                edit.add.push_back(store.canonicalize_tag_locked(expanded));
            }
        }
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
    return false;
}

} // namespace

bool autotag_admin_routes(core::Store& store, const http::Request& req, http::Response& resp) {
    if (handle_autotag_config_and_vocab(store, req, resp)) return true;
    if (handle_autotag_queue(store, req, resp)) return true;
    if (handle_tag_batches(store, req, resp)) return true;
    return handle_tag_cleanup_and_maintenance(store, req, resp);
}

} // namespace sakura::api
