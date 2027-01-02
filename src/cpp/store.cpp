#include "paths.hpp"
#include "store.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"
#include "util.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <numeric>
#include <sstream>
#include <string_view>
#include <type_traits>
#ifdef _WIN32
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace sakura::core {

static const char* kDefaultTagRules =
    "标签规范：按图片内容选择标签（原创 / AI / 游戏 / 动漫 / 角色 / Coser / 其他），每次最多 10 个，不重复目录标签。保存即生效，填错请自行修正。";

static const char* kDefaultUploadRules =
    "上传规范：仅上传有权分享且合规的图片。保留原文件名，至少填写一个标签并选择目标目录，目录名自动作为标签。上传即入库，传错请自行删除。";

static std::tm utc_time(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    gmtime_s(&tm, &t);
#else
    gmtime_r(&t, &tm);
#endif
    return tm;
}

static std::tm local_time(std::time_t t) {
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return tm;
}

std::string now_utc_iso() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    auto tm = utc_time(t);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string today_local_date() {
    auto now = std::chrono::system_clock::now();
    std::time_t t = std::chrono::system_clock::to_time_t(now);
    auto tm = local_time(t);
    char buf[16];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return buf;
}

std::string to_lower_ascii(std::string s) {
    return sakura::util::to_lower_ascii(std::move(s));
}

bool natural_less(const std::string& a, const std::string& b) {
    const auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
    const auto lower = [](unsigned char c) { return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c; };
    size_t i = 0;
    size_t j = 0;
    while (i < a.size() && j < b.size()) {
        if (is_digit(a[i]) && is_digit(b[j])) {
            while (i < a.size() && a[i] == '0') ++i;
            while (j < b.size() && b[j] == '0') ++j;
            const size_t first_a = i;
            const size_t first_b = j;
            while (i < a.size() && is_digit(a[i])) ++i;
            while (j < b.size() && is_digit(b[j])) ++j;
            const size_t len_a = i - first_a;
            const size_t len_b = j - first_b;
            if (len_a != len_b) return len_a < len_b;
            const int cmp = a.compare(first_a, len_a, b, first_b, len_b);
            if (cmp != 0) return cmp < 0;
        } else {
            const auto ca = lower(a[i++]);
            const auto cb = lower(b[j++]);
            if (ca != cb) return ca < cb;
        }
    }
    if (i != a.size() || j != b.size()) return i == a.size();
    if (a.size() != b.size()) return a.size() < b.size();
    return a < b;
}

std::vector<std::string> split_tags(const std::string& raw) {
    std::vector<std::string> out;
    std::string cur;
    auto push = [&]() {
        std::string t = sakura::util::trim(cur);
        cur.clear();
        if (t.empty()) return;
        for (const auto& ex : out) {
            if (to_lower_ascii(ex) == to_lower_ascii(t)) return;
        }
        out.push_back(t);
    };
    for (size_t i = 0; i < raw.size();) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == ',' || c == ';' || c == '\n' || c == '\r') {
            push();
            ++i;
        } else if (i + 2 < raw.size() && c == 0xEF &&
                   static_cast<unsigned char>(raw[i + 1]) == 0xBC &&
                   (static_cast<unsigned char>(raw[i + 2]) == 0x8C ||
                    static_cast<unsigned char>(raw[i + 2]) == 0x9B)) {
            push();
            i += 3;
        } else {
            cur.push_back(raw[i]);
            ++i;
        }
    }
    push();
    return out;
}

bool is_display_category_tag(const std::string& tag) {
    const auto low = to_lower_ascii(tag);
    return low == "r18" || low == "ai" || low == "coser" || low == "cos";
}

bool is_gated_rating(const std::string& tag) {
    const auto low = to_lower_ascii(tag);
    return low == "r18" || low == "coser" || low == "cos";
}

std::string canonical_rating_choice(const std::string& tag) {
    const auto low = to_lower_ascii(tag);
    if (low == "all_ages" || low == "default") return "all_ages";
    if (low == "r18") return "R18";
    if (low == "ai") return "AI";
    if (low == "coser" || low == "cos") return "Coser";
    return {};
}

std::vector<std::string> normalize_rating_selection(const std::vector<std::string>& raw,
                                                    bool legacy_implicit_all_ages,
                                                    bool allow_gated) {
    std::vector<std::string> out;
    for (const auto& tag : raw) {
        const auto choice = canonical_rating_choice(tag);
        if (choice.empty()) continue;
        if (!allow_gated && (choice == "R18" || choice == "Coser")) continue;
        if (std::find(out.begin(), out.end(), choice) == out.end()) out.push_back(choice);
    }
    if (legacy_implicit_all_ages && std::find(out.begin(), out.end(), "all_ages") == out.end()) {
        out.insert(out.begin(), "all_ages");
    }
    if (out.empty()) return {"all_ages"};
    return out;
}

std::string normalize_tag(const std::string& raw) {
    std::string out;
    size_t points = 0;
    bool space = false;
    for (size_t pos = 0; pos < raw.size() && points < 40;) {
        const size_t start = pos++;
        const auto lead = static_cast<unsigned char>(raw[start]);
        const size_t bytes = lead < 0xc0 ? 1 : lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
        unsigned point = bytes == 1 ? lead : lead & (0x7f >> bytes);
        while (pos - start < bytes && pos < raw.size() &&
               (static_cast<unsigned char>(raw[pos]) & 0xc0) == 0x80) {
            point = (point << 6) | (static_cast<unsigned char>(raw[pos++]) & 0x3f);
        }
        const bool whitespace = (point >= 9 && point <= 13) || point == 0x20 ||
            point == 0x85 || point == 0xa0 || point == 0x1680 ||
            (point >= 0x2000 && point <= 0x200a) || point == 0x2028 ||
            point == 0x2029 || point == 0x202f || point == 0x205f || point == 0x3000;
        if (whitespace) {
            space = !out.empty();
            continue;
        }
        if (space) {
            if (points == 39) break;
            out += ' ';
            ++points;
            space = false;
        }
        out.append(raw, start, pos - start);
        ++points;
    }
    return out;
}

static void normalize_unique_tags(std::vector<std::string>& tags, const std::string& excluded_key = {}) {
    std::unordered_set<std::string> seen{excluded_key, ""};
    for (auto& tag : tags) tag = normalize_tag(tag);
    std::erase_if(tags, [&](const auto& tag) { return !seen.insert(to_lower_ascii(tag)).second; });
}

std::vector<std::string> folder_tags(const std::string& folder) {
    std::vector<std::string> tags;
    std::unordered_set<std::string> seen;
    std::istringstream segments(folder);
    std::string segment;
    while (std::getline(segments, segment, '/')) {
        auto tag = normalize_tag(segment);
        if (!tag.empty() && seen.insert(to_lower_ascii(tag)).second) tags.push_back(std::move(tag));
    }
    return tags;
}

std::vector<std::string> Store::folder_tags_for_locked(const std::string& folder) const {
    auto tags = core::folder_tags(folder);
    std::erase_if(tags, [&](const auto& tag) {
        const auto key = to_lower_ascii(tag);
        return std::any_of(no_tag_folders_.begin(), no_tag_folders_.end(), [&](const auto& excluded) {
            return to_lower_ascii(excluded) == key;
        });
    });
    return tags;
}

static void sort_tags(std::vector<std::string>& tags) {
    std::sort(tags.begin(), tags.end(), [](const auto& a, const auto& b) {
        return to_lower_ascii(a) < to_lower_ascii(b);
    });
}

ImageTagUpdate edit_image_tags(ImageItem& image, const ImageTagEdit& edit) {
    const bool next_visible = edit.visible.value_or(image.visible);
    ImageTagUpdate update{&image, {}, next_visible, {image.id, {}, {}, std::nullopt, std::nullopt}};
    if (next_visible != image.visible) {
        update.delta.visible_before = image.visible;
        update.delta.visible_after = next_visible;
    }
    std::unordered_set<std::string> removed, present, before;
    for (const auto& tag : edit.remove) removed.insert(to_lower_ascii(normalize_tag(tag)));
    auto add_tag = [&](const auto& raw) {
        auto tag = normalize_tag(raw);
        if (!tag.empty() && present.insert(to_lower_ascii(tag)).second) update.tags.push_back(std::move(tag));
    };
    for (const auto& tag : image.tags) {
        before.insert(to_lower_ascii(tag));
        if (!removed.contains(to_lower_ascii(normalize_tag(tag)))) add_tag(tag);
    }
    for (const auto& tag : edit.add) add_tag(tag);
    sort_tags(update.tags);
    for (const auto& tag : update.tags) {
        if (!before.contains(to_lower_ascii(tag))) update.delta.added.push_back(tag);
    }
    for (const auto& tag : image.tags) {
        auto key = to_lower_ascii(tag);
        if (!present.contains(key) && before.erase(key)) update.delta.removed.push_back(tag);
    }
    return update;
}

std::string Store::canonicalize_tag_locked(const std::string& raw,
                                           const std::vector<TagVocabEntry>* vocab_override) const {
    auto tag = normalize_tag(raw);
    if (tag.empty()) return tag;
    const auto key = to_lower_ascii(tag);
    const TagVocabEntry* match = nullptr;
    bool ambiguous = false;
    const auto& vocab = vocab_override ? *vocab_override : tag_vocab_;
    for (const auto& entry : vocab) {
        if (to_lower_ascii(entry.key) == key) return entry.key;
        if (std::any_of(entry.aliases.begin(), entry.aliases.end(), [&](const auto& alias) {
            return to_lower_ascii(alias) == key;
        })) {
            ambiguous = match != nullptr;
            match = &entry;
        }
    }
    return match && !ambiguous ? match->key : tag;
}

std::vector<std::string> Store::expand_implies_locked(const std::vector<std::string>& tags,
                                                       const std::vector<TagVocabEntry>* vocab_override) const {
    const auto& vocab = vocab_override ? *vocab_override : tag_vocab_;
    std::unordered_map<std::string, const TagVocabEntry*> vocab_by_key;
    for (const auto& entry : vocab) vocab_by_key.emplace(to_lower_ascii(entry.key), &entry);

    std::vector<std::string> expanded;
    std::unordered_set<std::string> visited;
    auto enqueue = [&](const std::string& raw) {
        auto tag = canonicalize_tag_locked(raw, vocab_override);
        if (!tag.empty() && visited.insert(to_lower_ascii(tag)).second) expanded.push_back(std::move(tag));
    };
    for (const auto& tag : tags) enqueue(tag);
    for (size_t i = 0; i < expanded.size(); ++i) {
        const auto entry = vocab_by_key.find(to_lower_ascii(expanded[i]));
        if (entry == vocab_by_key.end()) continue;
        for (const auto& implied : entry->second->implies) enqueue(implied);
    }
    return expanded;
}

ImageTagUpdate Store::build_tag_update_locked(ImageItem& image, const ImageTagEdit& edit,
                                             bool expand_implies,
                                             const std::vector<TagVocabEntry>* vocab_override) const {
    ImageTagEdit normalized_edit = edit;
    for (auto& tag : normalized_edit.add) tag = canonicalize_tag_locked(tag, vocab_override);
    for (auto& tag : normalized_edit.remove) tag = canonicalize_tag_locked(tag, vocab_override);
    if (expand_implies) {
        normalized_edit.add = expand_implies_locked(normalized_edit.add, vocab_override);
        std::unordered_set<std::string> removed;
        for (const auto& tag : normalized_edit.remove) removed.insert(to_lower_ascii(tag));
        std::erase_if(normalized_edit.add, [&](const auto& tag) { return removed.contains(to_lower_ascii(tag)); });
    }
    return edit_image_tags(image, normalized_edit);
}

bool replace_tag(std::vector<std::string>& tags, const std::string& from, const std::string& to) {
    const auto source = to_lower_ascii(from);
    const auto target = to_lower_ascii(to);
    if (source == target) return false;
    if (!std::erase_if(tags, [&](const auto& tag) { return to_lower_ascii(tag) == source; })) return false;
    if (!to.empty() && std::none_of(tags.begin(), tags.end(), [&](const auto& tag) {
            return to_lower_ascii(tag) == target;
        })) tags.push_back(to);
    sort_tags(tags);
    return true;
}

size_t upsert_tag_vocab(std::vector<TagVocabEntry>& vocab, std::vector<TagVocabEntry> entries) {
    std::unordered_map<std::string, size_t> index;
    for (size_t i = 0; i < vocab.size(); ++i) index.emplace(to_lower_ascii(vocab[i].key), i);
    size_t saved = 0;
    for (auto& entry : entries) {
        entry.key = normalize_tag(entry.key);
        if (entry.key.empty()) continue;
        if (entry.category != "work" && entry.category != "character" && entry.category != "artist" &&
            entry.category != "rating" && entry.category != "meta") {
            entry.category = "meta";
        }
        auto key = to_lower_ascii(entry.key);
        normalize_unique_tags(entry.aliases, key);
        normalize_unique_tags(entry.implies, key);
        auto [it, inserted] = index.emplace(std::move(key), vocab.size());
        if (inserted) vocab.push_back(std::move(entry));
        else vocab[it->second] = std::move(entry);
        ++saved;
    }
    return saved;
}

void rename_tag_vocab(std::vector<TagVocabEntry>& vocab, const std::string& from, const std::string& to) {
    const auto source = to_lower_ascii(from);
    const auto replacement = normalize_tag(to);
    const auto target = to_lower_ascii(replacement);
    if (source == target) return;
    TagVocabEntry old;
    std::erase_if(vocab, [&](const auto& entry) {
        if (to_lower_ascii(entry.key) != source) return false;
        old = entry;
        return true;
    });
    auto update_implies = [&](TagVocabEntry& entry) {
        bool changed = false;
        for (auto& tag : entry.implies) {
            if (to_lower_ascii(tag) != source) continue;
            tag = replacement;
            changed = true;
        }
        if (changed) normalize_unique_tags(entry.implies, to_lower_ascii(entry.key));
    };
    for (auto& entry : vocab) update_implies(entry);
    if (target.empty()) return;

    auto found = std::find_if(vocab.begin(), vocab.end(), [&](const auto& entry) {
        return to_lower_ascii(entry.key) == target;
    });
    TagVocabEntry next = found == vocab.end() ? old : *found;
    if (found != vocab.end()) {
        if (next.zh.empty()) next.zh = old.zh;
        if (next.en.empty()) next.en = old.en;
        next.aliases.insert(next.aliases.end(), old.aliases.begin(), old.aliases.end());
        next.implies.insert(next.implies.end(), old.implies.begin(), old.implies.end());
    }
    next.key = replacement;
    update_implies(next);
    next.aliases.push_back(from);
    upsert_tag_vocab(vocab, {std::move(next)});
}

static json tag_vocab_display(const TagVocabEntry& entry) {
    return {{"key", entry.key}, {"zh", entry.zh}, {"en", entry.en}, {"category", entry.category},
            {"aliases", entry.aliases}, {"implies", entry.implies}};
}

void to_json(json& j, const TagVocabEntry& entry) {
    j = tag_vocab_display(entry);
}

void from_json(const json& j, TagVocabEntry& entry) {
    entry.key = j.at("key").get<std::string>();
    entry.zh = j.value("zh", "");
    entry.en = j.value("en", "");
    entry.category = j.value("category", "meta");
    entry.aliases = j.value("aliases", std::vector<std::string>{});
    entry.implies = j.value("implies", std::vector<std::string>{});
}

static void to_json(json& j, const TagBatchItem& item) {
    j = {{"imageId", item.image_id}, {"added", item.added}, {"removed", item.removed}};
    if (item.visible_before.has_value()) j["visibleBefore"] = *item.visible_before;
    if (item.visible_after.has_value()) j["visibleAfter"] = *item.visible_after;
}

static void from_json(const json& j, TagBatchItem& item) {
    j.at("imageId").get_to(item.image_id);
    j.at("added").get_to(item.added);
    j.at("removed").get_to(item.removed);
    if (auto it = j.find("visibleBefore"); it != j.end() && it->is_boolean()) item.visible_before = it->get<bool>();
    if (auto it = j.find("visibleAfter"); it != j.end() && it->is_boolean()) item.visible_after = it->get<bool>();
}

void to_json(json& j, const TagBatchRecord& batch) {
    j = {{"batchId", batch.batch_id}, {"createdUtc", batch.created_utc}, {"source", batch.source},
         {"note", batch.note}, {"rolledBack", batch.rolled_back}, {"rolledBackUtc", batch.rolled_back_utc},
         {"items", batch.items}};
}

static void from_json(const json& j, TagBatchRecord& batch) {
    j.at("batchId").get_to(batch.batch_id);
    batch.created_utc = j.value("createdUtc", "");
    batch.source = j.value("source", "");
    batch.note = j.value("note", "");
    batch.rolled_back = j.value("rolledBack", false);
    batch.rolled_back_utc = j.value("rolledBackUtc", "");
    j.at("items").get_to(batch.items);
}

void to_json(json& j, const AutotagTask& task) {
    j = {{"id", task.id}, {"imageId", task.image_id}, {"status", task.status}, {"engine", task.engine},
         {"similarity", task.similarity}, {"sourceUrl", task.source_url}, {"pixivId", task.pixiv_id},
         {"danbooruId", task.danbooru_id}, {"suggestedTags", task.suggested_tags},
         {"suggestedVocab", task.suggested_vocab}, {"ratingSuggestion", task.rating_suggestion},
         {"rawTags", task.raw_tags}, {"note", task.note}, {"error", task.error}, {"createdUtc", task.created_utc},
         {"updatedUtc", task.updated_utc}, {"appliedBatchId", task.applied_batch_id},
         {"mode", task.mode}, {"artist", task.artist}, {"claimedEpoch", task.claimed_epoch}};
}

void from_json(const json& j, AutotagTask& task) {
    task.id = j.value("id", "");
    task.image_id = j.value("imageId", "");
    task.status = j.at("status").get<std::string>();
    task.engine = j.value("engine", "");
    task.similarity = j.value("similarity", 0.0);
    task.source_url = j.value("sourceUrl", "");
    task.pixiv_id = j.value("pixivId", "");
    task.danbooru_id = j.value("danbooruId", "");
    task.suggested_tags = j.value("suggestedTags", std::vector<std::string>{});
    task.suggested_vocab = j.value("suggestedVocab", json::array()).get<json::array_t>();
    task.rating_suggestion = j.value("ratingSuggestion", "");
    task.raw_tags = j.value("rawTags", std::vector<std::string>{});
    task.note = j.value("note", "");
    task.error = j.value("error", "");
    task.created_utc = j.value("createdUtc", "");
    task.updated_utc = j.value("updatedUtc", "");
    task.applied_batch_id = j.value("appliedBatchId", "");
    task.mode = j.value("mode", "");
    task.artist = j.value("artist", "");
    task.claimed_epoch = j.value("claimedEpoch", int64_t{0});
}

// 兼容读取 .NET PascalCase 与 camelCase 字段
static const json* jget(const json& obj, const std::string& camel, const std::string& legacy_key) {
    if (!obj.is_object()) throw std::runtime_error("Expected JSON object for " + camel);
    auto it = obj.find(camel);
    if (it != obj.end() && !it->is_null()) return &(*it);
    it = obj.find(legacy_key);
    if (it != obj.end() && !it->is_null()) return &(*it);
    return nullptr;
}

static std::string jstr(const json& obj, const std::string& camel, const std::string& legacy_key, const std::string& def = "") {
    const json* p = jget(obj, camel, legacy_key);
    if (p && p->is_string()) return p->get<std::string>();
    return def;
}

static int64_t ji64(const json& obj, const std::string& camel, const std::string& legacy_key, int64_t def = 0) {
    const json* p = jget(obj, camel, legacy_key);
    if (p) {
        if (!p->is_number_integer()) throw std::runtime_error("Expected integer for " + camel);
        return p->get<int64_t>();
    }
    return def;
}

static int jint(const json& obj, const std::string& camel, const std::string& legacy_key, int def = 0) {
    return static_cast<int>(ji64(obj, camel, legacy_key, def));
}

static bool jbool(const json& obj, const std::string& camel, const std::string& legacy_key, bool def = false) {
    const json* p = jget(obj, camel, legacy_key);
    if (p && p->is_boolean()) return p->get<bool>();
    return def;
}

static std::vector<std::string> jstrvec(const json& obj, const std::string& camel, const std::string& legacy_key) {
    const json* p = jget(obj, camel, legacy_key);
    return p ? p->get<std::vector<std::string>>() : std::vector<std::string>{};
}

static std::vector<std::string> migrate_rating_tags(const std::vector<std::string>& raw) {
    std::vector<std::string> tags;
    for (const auto& tag : raw) {
        const auto choice = to_lower_ascii(tag) == "r16" ? "R18" : canonical_rating_choice(tag);
        if (!choice.empty() && std::find(tags.begin(), tags.end(), choice) == tags.end()) {
            tags.push_back(choice);
        }
    }
    return tags;
}

static const json* jarray(const json& obj, const std::string& camel, const std::string& legacy_key) {
    const auto* arr = jget(obj, camel, legacy_key);
    if (arr && !arr->is_array()) throw std::runtime_error("Expected array for " + camel);
    return arr;
}

static json nullable_string(const std::string& value) {
    return value.empty() ? json(nullptr) : json(value);
}

static bool read_json_file(const fs::path& p, json& out, bool allow_array = false) {
    if (!fs::exists(p)) return false;
    try {
        std::ifstream ifs(p, std::ios::binary);
        if (!ifs) throw std::runtime_error("could not open file");
        out = json::parse(ifs);
        if (!out.is_object() && !(allow_array && out.is_array())) {
            throw std::runtime_error("invalid JSON document type");
        }
        return true;
    } catch (const std::exception& ex) {
        throw std::runtime_error("Could not load " + utf8_path(p.filename()) + ": " + ex.what());
    }
}

template <typename T>
static void keep_last(std::vector<T>& items, size_t limit) {
    if (items.size() > limit) items.erase(items.begin(), items.end() - limit);
}

void write_file_atomic(const fs::path& p, std::string_view data, bool owner_only) {
    if (!p.parent_path().empty()) fs::create_directories(p.parent_path());
    fs::path tmp = p;
    tmp += "." + crypto::random_hex(8) + ".tmp";
    FILE* fp = nullptr;
    try {
#ifdef _WIN32
        fp = _wfopen(tmp.c_str(), L"wb");
#else
        fp = std::fopen(tmp.c_str(), "wb");
#endif
        if (!fp) throw std::runtime_error("could not open temp file");
#ifndef _WIN32
        if (owner_only) {
            std::error_code perm_ec;
            fs::permissions(tmp, fs::perms::owner_read | fs::perms::owner_write, perm_ec);
            if (perm_ec) throw fs::filesystem_error("permissions", tmp, perm_ec);
        }
#else
        (void)owner_only;
#endif
        if (!data.empty() && std::fwrite(data.data(), 1, data.size(), fp) != data.size()) {
            throw std::runtime_error("could not write temp file");
        }
        if (std::fflush(fp) != 0) throw std::runtime_error("could not flush temp file");
#ifdef _WIN32
        if (_commit(_fileno(fp)) != 0) throw std::runtime_error("could not commit temp file");
#else
        if (::fsync(::fileno(fp)) != 0) throw std::runtime_error("could not fsync temp file");
#endif
        if (std::fclose(fp) != 0) {
            fp = nullptr;
            throw std::runtime_error("could not close temp file");
        }
        fp = nullptr;
        std::error_code ec;
        if (!sakura::util::replace_file_atomic(tmp, p, ec)) {
            throw fs::filesystem_error("replace", tmp, p, ec);
        }
#ifndef _WIN32
        const fs::path dir = p.parent_path().empty() ? fs::path(".") : p.parent_path();
        const int dfd = ::open(dir.c_str(), O_RDONLY);
        if (dfd >= 0) {
            ::fsync(dfd);
            ::close(dfd);
        }
#endif
    } catch (...) {
        if (fp) std::fclose(fp);
        sakura::util::remove_quiet(tmp);
        throw;
    }
}

static void write_json_atomic(const fs::path& p, const json& j, bool owner_only = false) {
    write_file_atomic(p, j.dump(2), owner_only);
}

Store::Store(Paths paths) : paths_(std::move(paths)) {}

Store::~Store() {
    stop_requested_.store(true);
    std::scoped_lock lk(scan_thread_mtx_, phash_thread_mtx_);
    if (scan_thread_.joinable()) scan_thread_.join();
    if (phash_thread_.joinable()) phash_thread_.join();
}

bool Store::init() {
    std::unique_lock lk(mtx_);
    fs::create_directories(paths_.data_dir);
    fs::create_directories(paths_.thumbs_dir);
    fs::create_directories(paths_.trash_dir);
    fs::create_directories(paths_.bg_dir);
    fs::create_directories(paths_.review_uploads_dir);

    load_all_locked();
    if (data_key_.empty()) data_key_ = crypto::resolve_or_init_data_key(paths_.data_dir);

    // 已初始化站点拒绝空或过短的 sessionKey，防止密钥损坏后静默回退或踢掉会话。
    if (admin_file_loaded_ && !admin_.password_hash.empty() && admin_.session_key.size() < 32) {
        throw std::runtime_error(
            "data/admin.json 中 sessionKey 缺失或长度不足（至少 32 字符），已拒绝启动以防会话伪造；"
            "请恢复备份或删除 admin.json 重置");
    }

    // 若 admin.json 不存在或未初始化密码，自动生成初始口令与独立会话密钥并落盘
    if (admin_.password_hash.empty() || admin_.session_key.empty()) {
        const bool generated_password = admin_.password_hash.empty();
        if (admin_.session_key.empty()) admin_.session_key = crypto::random_hex(32);
        if (generated_password && admin_.user_session_key.empty()) admin_.user_session_key = crypto::random_hex(32);
        if (generated_password) {
            admin_.initial_password = crypto::generate_password(16);
            auto [h, s] = crypto::hash_password(admin_.initial_password);
            admin_.password_hash = h;
            admin_.salt = s;
            admin_.iterations = crypto::kDefaultPbkdf2Iterations;
        }
        save_admin_locked();
        if (generated_password) {
            std::cerr << "[sakura] Generated initial admin password for '" << admin_.username
                      << "' in data/admin.json\n";
        }
    }
    return true;
}

void Store::load_all_locked() {
    json j;
    // 1. admin.json
    admin_file_loaded_ = false;
    if (read_json_file(paths_.data_dir / "admin.json", j)) {
        admin_file_loaded_ = true;
        admin_.username = jstr(j, "username", "Username", "admin");
        admin_.password_hash = jstr(j, "passwordHash", "PasswordHash");
        admin_.salt = jstr(j, "salt", "Salt");
        admin_.iterations = jint(j, "iterations", "Iterations", crypto::kDefaultPbkdf2Iterations);
        admin_.password_changed_utc = jstr(j, "passwordChangedUtc", "PasswordChangedUtc");
        admin_.initial_password = jstr(j, "initialPassword", "InitialPassword");
        admin_.session_key = jstr(j, "sessionKey", "SessionKey");
        admin_.user_session_key = jstr(j, "userSessionKey", "UserSessionKey");
        const json* rt = jget(j, "ratingTags", "RatingTags");
        if (rt && rt->is_array()) {
            admin_.has_rating_tags = true;
            admin_.rating_tags = migrate_rating_tags(rt->get<std::vector<std::string>>());
        }
    }

    // 2. settings.json
    if (read_json_file(paths_.data_dir / "settings.json", j)) {
        settings_.site_name = jstr(j, "siteName", "SiteName", settings_.site_name);
        settings_.site_name_en = jstr(j, "siteNameEn", "SiteNameEn", settings_.site_name_en);
        settings_.tagline = jstr(j, "tagline", "Tagline", settings_.tagline);
        settings_.announcement = jstr(j, "announcement", "Announcement", settings_.announcement);
        settings_.contact = jstr(j, "contact", "Contact", settings_.contact);
        settings_.background_id = jstr(j, "backgroundId", "BackgroundId");
        settings_.background_blur = jint(j, "backgroundBlur", "BackgroundBlur", 14);
        settings_.background_dim = jint(j, "backgroundDim", "BackgroundDim", 28);
        settings_.page_size = jint(j, "pageSize", "PageSize", settings_.page_size);
        settings_.allow_video = jbool(j, "allowVideo", "AllowVideo", false);
        settings_.show_filenames = jbool(j, "showFilenames", "ShowFilenames", false);
        settings_.hero_enabled = jbool(j, "heroEnabled", "HeroEnabled", true);
        settings_.version = jstr(j, "version", "Version", settings_.version);
        settings_.tag_rules = jstr(j, "tagRules", "TagRules");
        settings_.guide = jstr(j, "guide", "Guide");
        settings_.upload_rules = jstr(j, "uploadRules", "UploadRules");
        const std::string access_mode = jstr(j, "siteAccessMode", "SiteAccessMode", "off");
        settings_.site_access_mode = access_mode == "password" ? "password" : "off";
        settings_.site_access_password_hash = jstr(j, "siteAccessPasswordHash", "SiteAccessPasswordHash");
        settings_.site_access_salt = jstr(j, "siteAccessSalt", "SiteAccessSalt");
        const int access_iters = jint(j, "siteAccessIterations", "SiteAccessIterations", crypto::kDefaultPbkdf2Iterations);
        settings_.site_access_iterations = (access_iters >= 10000 && access_iters <= 5000000)
            ? access_iters : crypto::kDefaultPbkdf2Iterations;
        settings_.site_access_version = jstr(j, "siteAccessVersion", "SiteAccessVersion");
        settings_.site_access_hint = jstr(j, "siteAccessHint", "SiteAccessHint");
        settings_.hide_from_search = jbool(j, "hideFromSearch", "HideFromSearch", true);
        settings_.encrypt_restricted_media = jbool(j, "encryptRestrictedMedia", "EncryptRestrictedMedia", false);
        settings_.strip_restricted_metadata = jbool(j, "stripRestrictedMetadata", "StripRestrictedMetadata", true);
    }

    // 3. library.json
    if (read_json_file(paths_.data_dir / "library.json", j)) {
        revision_ = ji64(j, "revision", "Revision", 1);
        last_index_utc_ = jstr(j, "lastIndexUtc", "LastIndexUtc", now_utc_iso());
        extra_tags_ = jstrvec(j, "extraTags", "ExtraTags");
        canonical_ids_ = jstr(j, "idAlgorithm", "IdAlgorithm") == "size-sha256-64k";
        if (const auto* aliases = jget(j, "imageIdAliases", "ImageIdAliases")) {
            image_id_aliases_ = aliases->get<decltype(image_id_aliases_)>();
        }
        if (const auto* paths = jget(j, "sourcePathAliases", "SourcePathAliases")) {
            source_path_aliases_ = paths->get<decltype(source_path_aliases_)>();
        }
        images_.clear();
        const json* arr = jarray(j, "images", "Images");
        if (!arr) throw std::runtime_error("library.json has no images list");
        for (const auto& item : *arr) {
            ImageItem im;
            im.id = jstr(item, "id", "Id");
            im.path = jstr(item, "path", "Path");
            im.folder = jstr(item, "folder", "Folder");
            im.extra_folders = jstrvec(item, "extraFolders", "ExtraFolders");
            im.tags = jstrvec(item, "tags", "Tags");
            im.size = ji64(item, "size", "Size");
            im.width = jint(item, "width", "Width");
            im.height = jint(item, "height", "Height");
            im.orientation = jint(item, "orientation", "Orientation", 1);
            im.visible = jbool(item, "visible", "Visible", true);
            im.added_utc = jstr(item, "addedUtc", "AddedUtc");
            im.modified_utc = jstr(item, "modifiedUtc", "ModifiedUtc");
            im.observed_utc = jstr(item, "observedUtc", "ObservedUtc");
            im.source_url = jstr(item, "sourceUrl", "SourceUrl");
            im.autotag_checked_utc = jstr(item, "autotagCheckedUtc", "AutotagCheckedUtc");
            im.pixiv_id = jstr(item, "pixivId", "PixivId");
            im.danbooru_id = jstr(item, "danbooruId", "DanbooruId");
            im.artist = jstr(item, "artist", "Artist");
            if (im.id.empty() || im.path.empty()) throw std::runtime_error("Invalid image in library.json");
            images_.push_back(std::move(im));
        }
        rebuild_index_map_locked();
    }

    // 4. users.json
    if (read_json_file(paths_.data_dir / "users.json", j)) {
        if (data_key_.empty()) data_key_ = crypto::resolve_or_init_data_key(paths_.data_dir);
        users_.clear();
        const json* arr = jarray(j, "users", "Users");
        const json* likes = jget(j, "likes", "Likes");
        if (!arr) throw std::runtime_error("users.json has no users list");
        if (likes && !likes->is_object()) throw std::runtime_error("Invalid likes in users.json");
        for (const auto& u : *arr) {
            UserAccount ua;
            ua.id = jstr(u, "id", "Id");
            ua.username = jstr(u, "username", "Username");
            ua.email = crypto::decrypt_field_at_rest(data_key_, jstr(u, "email", "Email"));
            ua.email_normalized = crypto::decrypt_field_at_rest(data_key_, jstr(u, "emailNormalized", "EmailNormalized"));
            ua.email_verified = jbool(u, "emailVerified", "EmailVerified", !ua.email_normalized.empty());
            ua.bio = jstr(u, "bio", "Bio");
            ua.password_hash = jstr(u, "passwordHash", "PasswordHash");
            ua.salt = jstr(u, "salt", "Salt");
            ua.iterations = jint(u, "iterations", "Iterations", crypto::kDefaultPbkdf2Iterations);
            ua.created_utc = jstr(u, "createdUtc", "CreatedUtc");
            ua.last_login_utc = jstr(u, "lastLoginUtc", "LastLoginUtc");
            ua.banned = jbool(u, "banned", "Banned", jbool(u, "disabled", "Disabled"));
            ua.ban_reason = jstr(u, "banReason", "BanReason");
            ua.banned_utc = jstr(u, "bannedUtc", "BannedUtc");
            ua.rating_unlocked_utc = jstr(u, "ratingUnlockedUtc", "RatingUnlockedUtc");
            ua.rating_unlocked_day = jstr(u, "ratingUnlockedDay", "RatingUnlockedDay");
            ua.rating_unlocked = jbool(u, "ratingUnlocked", "RatingUnlocked", !ua.rating_unlocked_utc.empty());
            ua.has_rating_scope = jbool(u, "hasRatingScope", "HasRatingScope", false);
            ua.rating_tags = migrate_rating_tags(jstrvec(u, "ratingTags", "RatingTags"));
            if (!ua.has_rating_scope &&
                std::find(ua.rating_tags.begin(), ua.rating_tags.end(), "all_ages") == ua.rating_tags.end()) {
                ua.rating_tags.insert(ua.rating_tags.begin(), "all_ages");
            }
            ua.password_reset_utc = jstr(u, "passwordResetUtc", "PasswordResetUtc");
            ua.review_permissions = jstrvec(u, "reviewPermissions", "ReviewPermissions");
            ua.rules_ack_hash = jstr(u, "rulesAckHash", "RulesAckHash");
            ua.rules_ack_utc = jstr(u, "rulesAckUtc", "RulesAckUtc");
            if (jget(u, "likedIds", "LikedIds")) ua.liked_ids = jstrvec(u, "likedIds", "LikedIds");
            else if (likes && likes->contains(ua.id)) ua.liked_ids = likes->at(ua.id).get<std::vector<std::string>>();
            if (ua.id.empty()) throw std::runtime_error("Invalid account in users.json");
            users_.push_back(std::move(ua));
        }
    }

    // 5. backgrounds.json
    if (read_json_file(paths_.data_dir / "backgrounds.json", j, true)) {
        backgrounds_.clear();
        const json* arr = j.is_array() ? &j : jarray(j, "items", "Items");
        if (!arr) throw std::runtime_error("Invalid backgrounds.json");
        for (const auto& b : *arr) {
            BackgroundItem bi;
            bi.id = jstr(b, "id", "Id");
            bi.file_name = jstr(b, "fileName", "FileName");
            bi.source_path = jstr(b, "sourcePath", "SourcePath");
            bi.label = jstr(b, "label", "Label");
            bi.added_utc = jstr(b, "addedUtc", "AddedUtc");
            bi.bytes = ji64(b, "bytes", "Bytes");
            if (bi.id.empty()) throw std::runtime_error("Invalid background in backgrounds.json");
            if (bi.bytes == 0 && !bi.file_name.empty()) {
                std::error_code ec;
                const auto bytes = fs::file_size(paths_.bg_dir / path_from_utf8(bi.file_name), ec);
                if (!ec) bi.bytes = static_cast<int64_t>(bytes);
            }
            backgrounds_.push_back(std::move(bi));
        }
    }

    // 6. invite-code.json
    if (read_json_file(paths_.data_dir / "invite-code.json", j)) {
        invite_code_ = jstr(j, "code", "Code");
        invite_day_ = jstr(j, "day", "Day");
        invite_generated_utc_ = jstr(j, "generatedUtc", "GeneratedUtc");
    }

    // 7. folders.json
    series_folders_.clear();
    folder_locks_.clear();
    if (read_json_file(paths_.data_dir / "folders.json", j) ||
        read_json_file(paths_.data_dir / "index-options.json", j)) {
        exclude_folders_ = jstrvec(j, "exclude", "Exclude");
        max_depth_ = jint(j, "maxDepth", "MaxDepth", 6);
        if (const auto* folders = jarray(j, "noTagFolders", "NoTagFolders")) {
            no_tag_folders_ = folders->get<std::vector<std::string>>();
            normalize_unique_tags(no_tag_folders_);
        }
        series_folders_ = jstrvec(j, "seriesFolders", "SeriesFolders");
        {
            std::unordered_set<std::string> seen;
            std::erase_if(series_folders_, [&](auto& folder) {
                std::replace(folder.begin(), folder.end(), '\\', '/');
                folder = sakura::util::trim(folder);
                return folder.empty() || !seen.insert(to_lower_ascii(folder)).second;
            });
        }
        if (const auto* locks = jarray(j, "folderLocks", "FolderLocks")) {
            std::unordered_set<std::string> seen_locks;
            for (const auto& entry : *locks) {
                if (!entry.is_object()) continue;
                std::string folder = jstr(entry, "folder", "Folder");
                std::replace(folder.begin(), folder.end(), '\\', '/');
                folder = sakura::util::trim(folder);
                while (!folder.empty() && folder.front() == '/') folder.erase(folder.begin());
                while (!folder.empty() && folder.back() == '/') folder.pop_back();
                const std::string key = to_lower_ascii(folder);
                std::string hash = jstr(entry, "passwordHash", "PasswordHash");
                std::string salt = jstr(entry, "salt", "Salt");
                std::string ver = jstr(entry, "version", "Version");
                if (folder.empty() || hash.empty() || salt.empty() || ver.empty() || !seen_locks.insert(key).second) continue;
                FolderLock lock;
                lock.folder = std::move(folder);
                lock.password_hash = std::move(hash);
                lock.salt = std::move(salt);
                const int iters = jint(entry, "iterations", "Iterations", crypto::kDefaultPbkdf2Iterations);
                lock.iterations = (iters >= 10000 && iters <= 5000000) ? iters : crypto::kDefaultPbkdf2Iterations;
                lock.version = std::move(ver);
                lock.hint = jstr(entry, "hint", "Hint");
                folder_locks_.push_back(std::move(lock));
            }
        }
    }

    // 8. review.json
    if (read_json_file(paths_.data_dir / "review.json", j) ||
        read_json_file(paths_.data_dir / "reviews.json", j)) {
        uploads_.clear();
        suggestions_.clear();
        deletions_.clear();
        permissions_.clear();
        if (auto* a = jarray(j, "uploads", "Uploads")) {
            for (const auto& x : *a) {
                UploadSubmission s;
                s.id = jstr(x, "id", "Id");
                s.file_name = jstr(x, "fileName", "FileName");
                s.temp_file = jstr(x, "tempFile", "TempFile", jstr(x, "storedName", "StoredName"));
                s.size = ji64(x, "size", "Size");
                s.width = jint(x, "width", "Width");
                s.height = jint(x, "height", "Height");
                s.tags = jstrvec(x, "tags", "Tags");
                s.username = jstr(x, "username", "Username");
                s.user_id = jstr(x, "userId", "UserId");
                s.created_utc = jstr(x, "createdUtc", "CreatedUtc");
                s.status = jstr(x, "status", "Status", "pending");
                s.target_folder = jstr(x, "targetFolder", "TargetFolder");
                s.image_id = jstr(x, "imageId", "ImageId");
                s.reject_reason = jstr(x, "rejectReason", "RejectReason");
                s.reviewed_by = jstr(x, "reviewedBy", "ReviewedBy");
                s.reviewed_utc = jstr(x, "reviewedUtc", "ReviewedUtc");
                uploads_.push_back(std::move(s));
            }
        }
        if (auto* a = jarray(j, "suggestions", "Suggestions")) {
            for (const auto& x : *a) {
                TagSuggestion s;
                s.id = jstr(x, "id", "Id");
                s.image_id = jstr(x, "imageId", "ImageId");
                s.tags = jstrvec(x, "tags", "Tags");
                s.note = jstr(x, "note", "Note");
                s.username = jstr(x, "username", "Username");
                s.user_id = jstr(x, "userId", "UserId");
                s.created_utc = jstr(x, "createdUtc", "CreatedUtc");
                s.status = jstr(x, "status", "Status", "pending");
                s.reviewed_by = jstr(x, "reviewedBy", "ReviewedBy");
                s.reviewed_utc = jstr(x, "reviewedUtc", "ReviewedUtc");
                s.reject_reason = jstr(x, "rejectReason", "RejectReason");
                suggestions_.push_back(std::move(s));
            }
        }
        if (auto* a = jarray(j, "deletions", "Deletions")) {
            for (const auto& x : *a) {
                DeletionSuggestion s;
                s.id = jstr(x, "id", "Id");
                s.image_id = jstr(x, "imageId", "ImageId");
                s.reason = jstr(x, "reason", "Reason");
                s.username = jstr(x, "username", "Username");
                s.user_id = jstr(x, "userId", "UserId");
                s.created_utc = jstr(x, "createdUtc", "CreatedUtc");
                s.status = jstr(x, "status", "Status", "pending");
                s.reviewed_by = jstr(x, "reviewedBy", "ReviewedBy");
                s.reviewed_utc = jstr(x, "reviewedUtc", "ReviewedUtc");
                s.reject_reason = jstr(x, "rejectReason", "RejectReason");
                deletions_.push_back(std::move(s));
            }
        }
        auto* permission_requests = jarray(j, "permissionRequests", "PermissionRequests");
        if (!permission_requests) permission_requests = jarray(j, "permissions", "Permissions");
        if (auto* a = permission_requests) {
            for (const auto& x : *a) {
                PermissionApplication s;
                s.id = jstr(x, "id", "Id");
                s.user_id = jstr(x, "userId", "UserId");
                s.username = jstr(x, "username", "Username");
                s.kinds = jstrvec(x, "kinds", "Kinds");
                s.reason = jstr(x, "reason", "Reason");
                s.created_utc = jstr(x, "createdUtc", "CreatedUtc");
                s.status = jstr(x, "status", "Status", "pending");
                s.reviewed_by = jstr(x, "reviewedBy", "ReviewedBy");
                s.reviewed_utc = jstr(x, "reviewedUtc", "ReviewedUtc");
                s.reject_reason = jstr(x, "rejectReason", "RejectReason");
                permissions_.push_back(std::move(s));
            }
        }
    }
    apply_image_aliases_locked();
    rebuild_like_index_locked();

    auto load_optional = [&](const char* filename, const char* key, auto& items, bool& corrupt) {
        const auto path = paths_.data_dir / filename;
        items.clear();
        corrupt = false;
        try {
            json doc;
            if (!read_json_file(path, doc)) return;
            const auto& array = doc.at(key);
            if (!array.is_array()) throw std::runtime_error(std::string(key) + " must be an array");
            items = array.template get<std::decay_t<decltype(items)>>();
        } catch (const std::exception& ex) {
            corrupt = true;
            std::cerr << "[sakura] Error loading " << filename << ": " << ex.what() << "\n";
        }
    };
    load_optional("tag-vocab.json", "entries", tag_vocab_, tag_vocab_corrupt_);
    load_optional("tag-batches.json", "batches", tag_batches_, tag_batches_corrupt_);
    load_optional("autotag-queue.json", "tasks", autotag_queue_, autotag_queue_corrupt_);
    keep_last(tag_batches_, max_tag_batches);
    keep_last(autotag_queue_, max_autotag_tasks);
}

const std::string& Store::canonical_image_id_locked(const std::string& id) const {
    const auto it = image_id_aliases_.find(id);
    return it == image_id_aliases_.end() ? id : it->second;
}

void Store::apply_image_aliases_locked() {
    if (image_id_aliases_.empty()) return;
    for (auto& user : users_) {
        std::unordered_set<std::string> seen;
        std::erase_if(user.liked_ids, [&](auto& id) {
            id = canonical_image_id_locked(id);
            return !seen.insert(id).second;
        });
    }
    for (auto& upload : uploads_) upload.image_id = canonical_image_id_locked(upload.image_id);
    for (auto& suggestion : suggestions_) suggestion.image_id = canonical_image_id_locked(suggestion.image_id);
    for (auto& deletion : deletions_) deletion.image_id = canonical_image_id_locked(deletion.image_id);
    if (std::none_of(backgrounds_.begin(), backgrounds_.end(), [&](const auto& item) {
        return item.id == settings_.background_id;
    })) {
        settings_.background_id = canonical_image_id_locked(settings_.background_id);
    }
    for (auto& background : backgrounds_) {
        const auto source = source_path_aliases_.find(background.source_path);
        if (source == source_path_aliases_.end()) continue;
        const auto image = id_to_idx_.find(source->second);
        if (image != id_to_idx_.end()) background.source_path = images_[image->second].path;
    }
}

void Store::rebuild_index_map_locked() {
    id_to_idx_.clear();
    id_to_idx_.reserve(images_.size());
    for (size_t i = 0; i < images_.size(); ++i) {
        id_to_idx_[images_[i].id] = i;
    }
}

static void add_image_source_fields(json& entry, const ImageItem& image) {
    if (!image.source_url.empty()) entry["sourceUrl"] = image.source_url;
    if (!image.pixiv_id.empty()) entry["pixivId"] = image.pixiv_id;
    if (!image.danbooru_id.empty()) entry["danbooruId"] = image.danbooru_id;
    if (!image.artist.empty()) entry["artist"] = image.artist;
}

static json library_document(const std::vector<ImageItem>& images, const std::vector<std::string>& extra_tags,
                             int64_t revision, const std::string& last_index_utc) {
    json arr = json::array();
    for (const auto& im : images) {
        json entry = {
            {"id", im.id},
            {"path", im.path},
            {"folder", im.folder},
            {"tags", im.tags},
            {"size", im.size},
            {"width", im.width},
            {"height", im.height},
            {"orientation", im.orientation},
            {"visible", im.visible},
            {"addedUtc", im.added_utc},
            {"modifiedUtc", im.modified_utc},
            {"observedUtc", im.observed_utc},
        };
        if (!im.extra_folders.empty()) entry["extraFolders"] = im.extra_folders;
        if (!im.autotag_checked_utc.empty()) entry["autotagCheckedUtc"] = im.autotag_checked_utc;
        add_image_source_fields(entry, im);
        arr.push_back(std::move(entry));
    }
    return {
        {"schemaVersion", 1},
        {"revision", revision},
        {"lastIndexUtc", last_index_utc},
        {"images", std::move(arr)},
        {"extraTags", extra_tags},
    };
}

static json build_library_doc(const std::vector<ImageItem>& images, const std::vector<std::string>& extra_tags,
                              int64_t revision, const std::string& last_index_utc, bool canonical_ids,
                              const std::unordered_map<std::string, std::string>& image_id_aliases,
                              const std::unordered_map<std::string, std::string>& source_path_aliases) {
    auto doc = library_document(images, extra_tags, revision, last_index_utc);
    if (canonical_ids) doc["idAlgorithm"] = "size-sha256-64k";
    if (!image_id_aliases.empty()) doc["imageIdAliases"] = image_id_aliases;
    if (!source_path_aliases.empty()) doc["sourcePathAliases"] = source_path_aliases;
    return doc;
}

json Store::scan_result_locked() const {
    json entries = json::object();
    for (const auto& im : images_) {
        entries[im.path] = {{"size", im.size}, {"modifiedUtc", im.modified_utc}, {"hash", im.id},
                            {"width", im.width}, {"height", im.height}, {"orientation", im.orientation}};
    }
    const auto& scan = last_scan_;
    std::ostringstream elapsed;
    const auto seconds = static_cast<int>(scan.seconds);
    elapsed << std::setfill('0') << std::setw(2) << seconds / 3600 << ':' << std::setw(2)
            << seconds / 60 % 60 << ':' << std::setw(2) << seconds % 60 << '.'
            << std::setw(3) << static_cast<int>(scan.seconds * 1000) % 1000;
    return {
        {"library", library_document(images_, extra_tags_, revision_, last_index_utc_)},
        {"shared", {{"version", 1}, {"entries", std::move(entries)}}},
        {"fileCount", scan.total + scan.duplicates}, {"total", scan.total}, {"added", scan.added},
        {"removed", scan.removed}, {"duplicates", scan.duplicates}, {"skippedFolders", scan.skipped_folders},
        {"elapsed", elapsed.str()},
    };
}

void Store::save_library_locked() {
    const auto doc = build_library_doc(images_, extra_tags_, revision_, last_index_utc_, canonical_ids_,
                                       image_id_aliases_, source_path_aliases_);
    write_json_atomic(paths_.data_dir / "library.json", doc);
}

void Store::save_tag_vocab_locked() {
    if (tag_vocab_corrupt_) {
        std::cerr << "[sakura] Refusing to overwrite corrupt tag-vocab.json\n";
        return;
    }
    write_json_atomic(paths_.data_dir / "tag-vocab.json", {{"schemaVersion", 1}, {"entries", tag_vocab_}});
}

void Store::save_tag_batches_locked() {
    if (tag_batches_corrupt_) {
        std::cerr << "[sakura] Refusing to overwrite corrupt tag-batches.json\n";
        return;
    }
    keep_last(tag_batches_, max_tag_batches);
    write_json_atomic(paths_.data_dir / "tag-batches.json", {{"schemaVersion", 1}, {"batches", tag_batches_}});
}

void Store::save_autotag_queue_locked() {
    if (autotag_queue_corrupt_) {
        std::cerr << "[sakura] Refusing to overwrite corrupt autotag-queue.json\n";
        return;
    }
    keep_last(autotag_queue_, max_autotag_tasks);
    write_json_atomic(paths_.data_dir / "autotag-queue.json", {{"schemaVersion", 1}, {"tasks", autotag_queue_}});
}

void Store::commit_tag_write_locked(TagWrite write) {
    // 变更任何内存状态前先确认目标持久化文件完好，并优先落盘附属文件，避免异常时内存与磁盘分叉。
    if (write.batches && tag_batches_corrupt_) {
        throw std::runtime_error("tag-batches.json is corrupt; refusing to apply write");
    }
    if (write.vocab && tag_vocab_corrupt_) {
        throw std::runtime_error("tag-vocab.json is corrupt; refusing to apply write");
    }
    if (write.queue && autotag_queue_corrupt_) {
        throw std::runtime_error("autotag-queue.json is corrupt; refusing to apply write");
    }
    if (write.batches) {
        keep_last(*write.batches, max_tag_batches);
        write_json_atomic(paths_.data_dir / "tag-batches.json", {{"schemaVersion", 1}, {"batches", *write.batches}});
    }
    if (write.vocab) {
        write_json_atomic(paths_.data_dir / "tag-vocab.json", {{"schemaVersion", 1}, {"entries", *write.vocab}});
    }
    if (write.queue) {
        keep_last(*write.queue, max_autotag_tasks);
        write_json_atomic(paths_.data_dir / "autotag-queue.json", {{"schemaVersion", 1}, {"tasks", *write.queue}});
    }

    const int64_t prev_revision = revision_;
    std::vector<std::pair<ImageItem*, std::pair<std::vector<std::string>, bool>>> prev_images;
    std::optional<std::vector<std::string>> prev_extra_tags;
    struct PrevMeta {
        ImageItem* image;
        std::string source_url;
        std::string pixiv_id;
        std::string danbooru_id;
        std::string artist;
        std::string checked_utc;
    };
    std::vector<PrevMeta> prev_meta;
    prev_images.reserve(write.images.size());
    for (auto& item : write.images) {
        prev_images.emplace_back(item.image, std::make_pair(item.image->tags, item.image->visible));
        item.image->tags = std::move(item.tags);
        item.image->visible = item.visible;
    }
    if (write.extra_tags) {
        prev_extra_tags.emplace(std::move(extra_tags_));
        extra_tags_ = std::move(*write.extra_tags);
    }
    bool image_metadata_changed = false;
    auto apply_metadata = [&](std::string& current, std::string& next) {
        if (next.empty() || next == current) return;
        current = std::move(next);
        image_metadata_changed = true;
    };
    prev_meta.reserve(write.sources.size() + write.checked_images.size());
    for (auto& item : write.sources) {
        prev_meta.push_back({item.image, item.image->source_url, item.image->pixiv_id,
                             item.image->danbooru_id, item.image->artist, item.image->autotag_checked_utc});
        apply_metadata(item.image->source_url, item.source_url);
        apply_metadata(item.image->pixiv_id, item.pixiv_id);
        apply_metadata(item.image->danbooru_id, item.danbooru_id);
        apply_metadata(item.image->artist, item.artist);
    }
    for (auto& [image, timestamp] : write.checked_images) {
        prev_meta.push_back({image, image->source_url, image->pixiv_id,
                             image->danbooru_id, image->artist, image->autotag_checked_utc});
        apply_metadata(image->autotag_checked_utc, timestamp);
    }
    if (write.bump_revision || !write.images.empty() || write.extra_tags || image_metadata_changed) {
        ++revision_;
        try {
            save_library_locked();
        } catch (...) {
            revision_ = prev_revision;
            for (auto& [img_ptr, old_val] : prev_images) {
                img_ptr->tags = std::move(old_val.first);
                img_ptr->visible = old_val.second;
            }
            if (prev_extra_tags) extra_tags_ = std::move(*prev_extra_tags);
            for (auto it = prev_meta.rbegin(); it != prev_meta.rend(); ++it) {
                it->image->source_url = std::move(it->source_url);
                it->image->pixiv_id = std::move(it->pixiv_id);
                it->image->danbooru_id = std::move(it->danbooru_id);
                it->image->artist = std::move(it->artist);
                it->image->autotag_checked_utc = std::move(it->checked_utc);
            }
            throw;
        }
    }
    if (write.batches) tag_batches_ = std::move(*write.batches);
    if (write.vocab) tag_vocab_ = std::move(*write.vocab);
    if (write.queue) autotag_queue_ = std::move(*write.queue);
}

json Store::settings_json_locked() const {
    return {
        {"siteName", settings_.site_name},
        {"siteNameEn", settings_.site_name_en},
        {"tagline", settings_.tagline},
        {"announcement", settings_.announcement},
        {"contact", settings_.contact},
        {"backgroundId", nullable_string(settings_.background_id)},
        {"backgroundBlur", settings_.background_blur},
        {"backgroundDim", settings_.background_dim},
        {"pageSize", settings_.page_size},
        {"allowVideo", settings_.allow_video},
        {"showFilenames", settings_.show_filenames},
        {"heroEnabled", settings_.hero_enabled},
        {"version", settings_.version},
        {"tagRules", settings_.tag_rules},
        {"guide", settings_.guide},
        {"uploadRules", settings_.upload_rules},
        {"siteAccessMode", settings_.site_access_mode},
        {"siteAccessHint", settings_.site_access_hint},
        {"siteAccessConfigured", !settings_.site_access_password_hash.empty()},
        {"hideFromSearch", settings_.hide_from_search},
        {"encryptRestrictedMedia", settings_.encrypt_restricted_media},
        {"stripRestrictedMetadata", settings_.strip_restricted_metadata},
    };
}

void Store::save_settings_locked() {
    json j = settings_json_locked();
    j.erase("siteAccessConfigured");
    if (!settings_.site_access_password_hash.empty()) {
        j["siteAccessPasswordHash"] = settings_.site_access_password_hash;
        j["siteAccessSalt"] = settings_.site_access_salt;
        j["siteAccessIterations"] = settings_.site_access_iterations;
        j["siteAccessVersion"] = settings_.site_access_version;
    }
    write_json_atomic(paths_.data_dir / "settings.json", j, true);
}

void Store::save_admin_locked() {
    json j = {
        {"username", admin_.username},
        {"passwordHash", admin_.password_hash},
        {"salt", admin_.salt},
        {"iterations", admin_.iterations},
        {"passwordChangedUtc", nullable_string(admin_.password_changed_utc)},
        {"initialPassword", nullable_string(admin_.initial_password)},
        {"sessionKey", admin_.session_key},
        {"userSessionKey", nullable_string(admin_.user_session_key)},
        {"ratingTags", admin_.has_rating_tags ? json(admin_.rating_tags) : json(nullptr)},
    };
    write_file_atomic(paths_.data_dir / "admin.json", j.dump(2), true);
}

UsersSnapshot Store::snapshot_users_locked(bool rebuild_likes) {
    if (data_key_.empty()) data_key_ = crypto::resolve_or_init_data_key(paths_.data_dir);
    if (rebuild_likes) rebuild_like_index_locked();
    ++users_version_;
    return UsersSnapshot{users_version_, users_, data_key_};
}

// 约束：绝不在本函数内获取 mtx_，保证锁序恒为单向（mtx_ -> users_io_mtx_ 或各自独立），防止死锁。
void Store::flush_users_snapshot(const UsersSnapshot& snapshot) {
    if (snapshot.version == 0) return;
    std::lock_guard<std::mutex> io_lock(users_io_mtx_);
    if (snapshot.version <= users_flushed_version_) return;
    json arr = json::array();
    json likes = json::object();
    for (const auto& u : snapshot.users) {
        const std::string enc_email = crypto::encrypt_field_at_rest(snapshot.data_key, u.email);
        const std::string enc_email_norm = crypto::encrypt_field_at_rest(snapshot.data_key, u.email_normalized);
        arr.push_back({
            {"id", u.id},
            {"username", u.username},
            {"email", nullable_string(enc_email)},
            {"emailNormalized", nullable_string(enc_email_norm)},
            {"emailVerified", u.email_verified},
            {"bio", u.bio},
            {"passwordHash", u.password_hash},
            {"salt", u.salt},
            {"iterations", u.iterations},
            {"createdUtc", u.created_utc},
            {"lastLoginUtc", nullable_string(u.last_login_utc)},
            {"disabled", u.banned},
            {"banReason", nullable_string(u.ban_reason)},
            {"bannedUtc", nullable_string(u.banned_utc)},
            {"ratingUnlocked", u.rating_unlocked},
            {"ratingUnlockedUtc", nullable_string(u.rating_unlocked_utc)},
            {"ratingUnlockedDay", nullable_string(u.rating_unlocked_day)},
            {"hasRatingScope", u.has_rating_scope},
            {"ratingTags", u.rating_tags},
            {"passwordResetUtc", nullable_string(u.password_reset_utc)},
            {"reviewPermissions", u.review_permissions},
            {"rulesAckHash", u.rules_ack_hash},
            {"rulesAckUtc", nullable_string(u.rules_ack_utc)},
        });
        likes[u.id] = u.liked_ids;
    }
    write_json_atomic(paths_.data_dir / "users.json", json{{"schemaVersion", 4}, {"users", arr}, {"likes", likes}}, true);
    users_flushed_version_ = snapshot.version;
}

void Store::save_users_locked(bool rebuild_likes) {
    flush_users_snapshot(snapshot_users_locked(rebuild_likes));
}

ReviewsSnapshot Store::snapshot_reviews_locked() {
    ++reviews_version_;
    return ReviewsSnapshot{reviews_version_, uploads_, suggestions_, deletions_, permissions_};
}

// 约束：绝不在本函数内获取 mtx_，保证锁序恒为单向（mtx_ -> reviews_io_mtx_ 或各自独立），防止死锁。
void Store::flush_reviews_snapshot(const ReviewsSnapshot& snapshot) {
    if (snapshot.version == 0) return;
    std::lock_guard<std::mutex> io_lock(reviews_io_mtx_);
    if (snapshot.version <= reviews_flushed_version_) return;
    json up = json::array();
    for (const auto& s : snapshot.uploads) {
        up.push_back({
            {"id", s.id}, {"fileName", s.file_name}, {"storedName", s.temp_file},
            {"size", s.size}, {"width", s.width}, {"height", s.height}, {"tags", s.tags},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"targetFolder", s.target_folder}, {"imageId", s.image_id},
            {"rejectReason", s.reject_reason}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
        });
    }
    json sg = json::array();
    for (const auto& s : snapshot.suggestions) {
        sg.push_back({
            {"id", s.id}, {"imageId", s.image_id}, {"tags", s.tags}, {"note", s.note},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
            {"rejectReason", s.reject_reason},
        });
    }
    json dl = json::array();
    for (const auto& s : snapshot.deletions) {
        dl.push_back({
            {"id", s.id}, {"imageId", s.image_id}, {"reason", s.reason},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
            {"rejectReason", s.reject_reason},
        });
    }
    json pm = json::array();
    for (const auto& s : snapshot.permissions) {
        pm.push_back({
            {"id", s.id}, {"userId", s.user_id}, {"username", s.username}, {"kinds", s.kinds},
            {"reason", s.reason}, {"createdUtc", s.created_utc}, {"status", s.status},
            {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)}, {"rejectReason", s.reject_reason},
        });
    }
    write_json_atomic(paths_.data_dir / "review.json", json{{"schemaVersion", 2},
                      {"uploads", up}, {"suggestions", sg}, {"deletions", dl}, {"permissionRequests", pm}});
    reviews_flushed_version_ = snapshot.version;
}

void Store::save_reviews_locked() {
    flush_reviews_snapshot(snapshot_reviews_locked());
}

void Store::save_backgrounds_locked() {
    json arr = json::array();
    for (const auto& b : backgrounds_) {
        arr.push_back({
            {"id", b.id}, {"fileName", b.file_name}, {"sourcePath", b.source_path},
            {"label", b.label}, {"addedUtc", b.added_utc}, {"bytes", b.bytes},
        });
    }
    write_json_atomic(paths_.data_dir / "backgrounds.json", arr);
}

void Store::save_index_options_locked() {
    json locks = json::array();
    for (const auto& lock : folder_locks_) {
        locks.push_back({
            {"folder", lock.folder},
            {"passwordHash", lock.password_hash},
            {"salt", lock.salt},
            {"iterations", lock.iterations},
            {"version", lock.version},
            {"hint", lock.hint},
        });
    }
    json doc = {
        {"exclude", exclude_folders_},
        {"maxDepth", max_depth_},
        {"noTagFolders", no_tag_folders_},
        {"seriesFolders", series_folders_},
    };
    if (!locks.empty()) doc["folderLocks"] = std::move(locks);
    write_json_atomic(paths_.data_dir / "folders.json", doc, true);
}

void Store::append_move_log_locked(const json& entry) {
    append_move_logs_locked({entry});
}

void Store::append_move_logs_locked(const std::vector<json>& entries) {
    fs::path p = paths_.data_dir / "move-log.json";
    try {
        json arr = json::array();
        json existing;
        if (read_json_file(p, existing, true)) {
            if (!existing.is_array()) throw std::runtime_error("Invalid move-log.json");
            arr = std::move(existing);
        }
        for (const auto& entry : entries) arr.push_back(entry);
        if (arr.size() > 2000) arr.erase(arr.begin(), arr.end() - 2000);
        write_json_atomic(p, arr);
    } catch (const std::exception& ex) {
        sakura::util::log_error("move-log", std::string("data/move-log.json: ") + ex.what());
        throw;
    }
}

SiteSettings Store::settings_copy() {
    std::shared_lock lk(mtx_);
    return settings_;
}

AdminAccount Store::admin_copy() {
    std::shared_lock lk(mtx_);
    return admin_;
}

std::string Store::default_tag_rules() {
    return kDefaultTagRules;
}

std::string Store::default_upload_rules() {
    return kDefaultUploadRules;
}

std::string Store::effective_tag_rules_locked() const {
    const auto text = sakura::util::trim(settings_.tag_rules);
    return text.empty() ? kDefaultTagRules : text;
}

std::string Store::effective_upload_rules_locked() const {
    const auto text = sakura::util::trim(settings_.upload_rules);
    return text.empty() ? kDefaultUploadRules : text;
}

std::string Store::review_rules_hash_locked() const {
    return crypto::sha256_hex(effective_tag_rules_locked() + '\0' + effective_upload_rules_locked()).substr(0, 16);
}

static std::string modified_utc(fs::file_time_type modified) {
    const auto t = std::chrono::system_clock::to_time_t(
        std::chrono::time_point_cast<std::chrono::system_clock::duration>(fs::file_time_type::clock::to_sys(modified)));
    auto tm = utc_time(t);
    char formatted[32];
    std::strftime(formatted, sizeof(formatted), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return formatted;
}

static std::string normalize_scan_folder(const fs::path& root, std::string filter) {
    std::replace(filter.begin(), filter.end(), '\\', '/');
    if (filter.find(':') != std::string::npos) throw std::runtime_error("Invalid folder filter");
    fs::path relative;
    std::istringstream segments(filter);
    std::string segment;
    while (std::getline(segments, segment, '/')) {
        if (segment == "..") throw std::runtime_error("Invalid folder filter");
        if (!segment.empty() && segment != ".") relative /= path_from_utf8(segment);
    }
    auto path = root;
    for (const auto& part : relative) {
        path /= part;
        const auto status = fs::symlink_status(path);
        if (fs::is_symlink(status)) throw std::runtime_error("Invalid folder filter");
        if (!fs::is_directory(status)) break;
    }
    auto normalized = utf8_path(relative);
    if (normalized == "未分类" && !fs::is_directory(path)) throw std::runtime_error("Invalid folder filter");
    return normalized;
}

static void sync_scan_folder_tags(ImageItem& image, const std::unordered_set<std::string>& no_tags,
                                  const std::vector<std::string>& old_tags = {}) {
    std::unordered_set<std::string> remove;
    for (const auto& tag : old_tags) remove.insert(to_lower_ascii(tag));
    std::erase_if(image.tags, [&](const auto& tag) { return remove.contains(to_lower_ascii(tag)); });

    std::unordered_set<std::string> present = no_tags;
    for (const auto& tag : image.tags) present.insert(to_lower_ascii(tag));
    for (auto& tag : core::folder_tags(image.folder)) {
        if (present.insert(to_lower_ascii(tag)).second) image.tags.push_back(std::move(tag));
    }
    sort_tags(image.tags);
}

ScanResult Store::reindex(bool force_full, const std::string& folder_filter) {
    const auto norm_filter = normalize_scan_folder(paths_.source_root, folder_filter);
    if (scan_running_.exchange(true)) {
        std::shared_lock lk(mtx_);
        return last_scan_;
    }
    return reindex_body(force_full, norm_filter);
}

bool Store::start_reindex_async(bool force_full, const std::string& folder_filter) {
    std::lock_guard lk(scan_thread_mtx_);
    const auto norm_filter = normalize_scan_folder(paths_.source_root, folder_filter);
    if (scan_running_.exchange(true)) return false;
    try {
        if (scan_thread_.joinable()) scan_thread_.join();
        scan_thread_ = std::thread([this, force_full, norm_filter]() {
            try {
                reindex_body(force_full, norm_filter);
            } catch (const std::exception& ex) {
                std::unique_lock lock(mtx_);
                scan_log_.push_back("[" + now_utc_iso() + "] failed: " + ex.what());
                if (scan_log_.size() > 50) scan_log_.erase(scan_log_.begin());
            }
        });
    } catch (const std::exception& ex) {
        scan_running_.store(false);
        std::unique_lock lock(mtx_);
        scan_log_.push_back("[" + now_utc_iso() + "] failed to start scan: " + ex.what());
        if (scan_log_.size() > 50) scan_log_.erase(scan_log_.begin());
        return false;
    }
    return true;
}

bool Store::start_phash_scan_async(int max_distance) {
    max_distance = std::clamp(max_distance, 0, 16);
    std::lock_guard thread_lock(phash_thread_mtx_);
    {
        std::unique_lock lk(mtx_);
        if (phash_running_.exchange(true)) return false;
        phash_current_.store(0);
        phash_total_.store(0);
        phash_last_error_.clear();
    }
    try {
        if (phash_thread_.joinable()) phash_thread_.join();
        phash_thread_ = std::thread(&Store::phash_scan_body, this, max_distance);
    } catch (const std::exception& ex) {
        std::unique_lock lk(mtx_);
        phash_running_.store(false);
        phash_last_error_ = ex.what();
        return false;
    }
    return true;
}

void Store::phash_scan_body(int max_distance) {
    const struct ResetScan {
        std::atomic<bool>& running;
        ~ResetScan() { running.store(false); }
    } reset{phash_running_};

    try {
        struct ScanImage {
            std::string id, path, name, modified_utc, folder;
            std::vector<std::string> tags;
            int64_t size;
            int w, h, likes;
            uint64_t hash = 0;

            int64_t area() const { return static_cast<int64_t>(w) * h; }
        };
        std::vector<ScanImage> snapshot;
        fs::path source_root, cache_path;
        {
            std::shared_lock lk(mtx_);
            source_root = paths_.source_root;
            cache_path = paths_.data_dir / "phash-cache.json";
            snapshot.reserve(images_.size());
            for (const auto& im : images_) {
                snapshot.push_back({im.id, im.path, im.file_name(), im.modified_utc, im.folder, im.tags,
                                    im.size, im.width, im.height, image_likes_locked(im.id)});
            }
            phash_total_.store(static_cast<int>(snapshot.size()));
        }

        json cached_hashes = json::object();
        try {
            json cache;
            if (read_json_file(cache_path, cache) && cache["schemaVersion"] == 1) {
                auto hashes = cache.find("hashes");
                if (hashes != cache.end() && hashes->is_object()) cached_hashes = std::move(*hashes);
            }
        } catch (const std::runtime_error&) {
            // 缓存可从磁盘图片文件重建。
        }

        json updated_hashes = json::object();
        std::vector<const ScanImage*> valid;
        valid.reserve(snapshot.size());
        for (auto& im : snapshot) {
            if (stop_requested_.load()) return;
            const auto cached = cached_hashes.find(im.id);
            bool hit = false;
            if (cached != cached_hashes.end() && cached->is_object()) {
                const auto hash = cached->find("hash");
                const auto size = cached->find("size");
                const auto modified = cached->find("modifiedUtc");
                if (hash != cached->end() && hash->is_string() &&
                    size != cached->end() && size->is_number_integer() && *size == im.size &&
                    modified != cached->end() && *modified == im.modified_utc) {
                    const auto& hex = hash->get_ref<const std::string&>();
                    if (hex.size() == 16 && hex.find_first_not_of("0123456789abcdef") == std::string::npos) {
                        hit = std::from_chars(hex.data(), hex.data() + hex.size(), im.hash, 16).ec == std::errc{};
                    }
                }
            }
            if (hit) {
                updated_hashes[im.id] = *cached;
                valid.push_back(&im);
            } else if (img::compute_dhash64(utf8_path(source_root / path_from_utf8(im.path)), im.hash)) {
                std::string hex(16, '0');
                uint64_t value = im.hash;
                for (auto digit = hex.rbegin(); digit != hex.rend(); ++digit) {
                    *digit = "0123456789abcdef"[value & 0xf];
                    value >>= 4;
                }
                updated_hashes[im.id] = {{"hash", std::move(hex)}, {"size", im.size}, {"modifiedUtc", im.modified_utc}};
                valid.push_back(&im);
            }
            ++phash_current_;
        }
        write_json_atomic(cache_path, {{"schemaVersion", 1}, {"hashes", std::move(updated_hashes)}});

        std::vector<size_t> parent(valid.size());
        std::iota(parent.begin(), parent.end(), size_t{0});
        std::vector<size_t> component_size(valid.size(), 1);
        const auto root = [&](size_t index) {
            while (parent[index] != index) {
                parent[index] = parent[parent[index]];
                index = parent[index];
            }
            return index;
        };
        for (size_t i = 0; i < valid.size(); ++i) {
            if (stop_requested_.load()) return;
            for (size_t j = i + 1; j < valid.size(); ++j) {
                if (img::hamming_distance64(valid[i]->hash, valid[j]->hash) > max_distance) continue;
                size_t a = root(i);
                size_t b = root(j);
                if (a == b) continue;
                if (component_size[a] < component_size[b]) std::swap(a, b);
                parent[b] = a;
                component_size[a] += component_size[b];
            }
        }

        std::unordered_map<size_t, std::vector<const ScanImage*>> components;
        for (size_t i = 0; i < valid.size(); ++i) {
            const size_t leader = root(i);
            if (component_size[leader] >= 2) components[leader].push_back(valid[i]);
        }
        std::vector<std::vector<const ScanImage*>> groups;
        groups.reserve(components.size());
        for (auto& [_, members] : components) {
            std::sort(members.begin(), members.end(), [](const ScanImage* a, const ScanImage* b) {
                if (a->area() != b->area()) return a->area() > b->area();
                if (a->size != b->size) return a->size > b->size;
                if (a->modified_utc != b->modified_utc) return a->modified_utc > b->modified_utc;
                return a->id < b->id;
            });
            groups.push_back(std::move(members));
        }
        std::sort(groups.begin(), groups.end(), [](const auto& a, const auto& b) {
            if (a.front()->area() != b.front()->area()) return a.front()->area() > b.front()->area();
            if (a.size() != b.size()) return a.size() > b.size();
            return a.front()->id < b.front()->id;
        });
        if (groups.size() > 100) groups.resize(100);

        json result = json::array();
        for (const auto& group : groups) {
            const auto* best = group.front();
            json items = json::array();
            for (const auto* im : group) {
                items.push_back({
                    {"id", im->id}, {"name", im->name}, {"folder", im->folder},
                    {"w", im->w}, {"h", im->h}, {"size", im->size}, {"tags", im->tags},
                    {"likes", im->likes}, {"thumb", "/img/" + im->id + "/480.jpg"},
                    {"distance", img::hamming_distance64(best->hash, im->hash)},
                });
            }
            result.push_back({{"bestId", best->id}, {"items", std::move(items)}});
        }

        auto finished_utc = now_utc_iso();
        std::unique_lock lk(mtx_);
        // 清理感知哈希扫描期间已被删除或合并的图片 ID，防止已删条目复活。
        json pruned = json::array();
        for (auto& group : result) {
            json kept = json::array();
            for (auto& item : group["items"]) {
                if (id_to_idx_.contains(item.value("id", ""))) kept.push_back(std::move(item));
            }
            if (kept.size() < 2) continue;
            group["bestId"] = kept[0].value("id", "");
            group["items"] = std::move(kept);
            pruned.push_back(std::move(group));
        }
        phash_max_dist_ = max_distance;
        phash_groups_ = std::move(pruned);
        phash_finished_utc_ = std::move(finished_utc);
        phash_last_error_.clear();
    } catch (const std::exception& ex) {
        std::unique_lock lk(mtx_);
        phash_last_error_ = ex.what();
    }
}

json Store::phash_status() const {
    std::shared_lock lk(mtx_);
    return {
        {"running", phash_running_.load()},
        {"current", phash_current_.load()},
        {"total", phash_total_.load()},
        {"maxDistance", phash_max_dist_},
        {"groupCount", phash_groups_.size()},
        {"groups", phash_groups_},
        {"finishedUtc", phash_finished_utc_},
        {"error", phash_last_error_},
    };
}

void Store::prune_phash_groups_locked(const std::unordered_set<std::string>& removed_ids) {
    if (removed_ids.empty() || !phash_groups_.is_array()) return;
    json next = json::array();
    for (auto& group : phash_groups_) {
        if (!group.contains("items") || !group["items"].is_array()) continue;
        json kept = json::array();
        for (auto& item : group["items"]) {
            if (!removed_ids.contains(item.value("id", ""))) kept.push_back(std::move(item));
        }
        if (kept.size() < 2) continue;
        group["bestId"] = kept[0].value("id", "");
        group["items"] = std::move(kept);
        next.push_back(std::move(group));
    }
    phash_groups_ = std::move(next);
}

size_t Store::prune_orphan_likes_locked() {
    size_t removed = 0;
    for (auto& u : users_) {
        removed += std::erase_if(u.liked_ids, [&](const std::string& iid) {
            return !id_to_idx_.contains(iid);
        });
    }
    if (removed > 0) save_users_locked(true);
    return removed;
}

ScanResult Store::reindex_body(bool force_full, const std::string& norm_filter) {
    const struct ResetScan {
        std::atomic<bool>& running;
        ~ResetScan() { running.store(false); }
    } reset{scan_running_};
    scan_current_.store(0);
    scan_total_.store(0);

    const auto started = std::chrono::steady_clock::now();
    ScanResult res;
    std::vector<std::string> excludes, no_tags;
    std::vector<ImageItem> previous;
    bool canonical;
    std::unordered_map<std::string, std::string> aliases, source_aliases;
    int depth;
    {
        std::shared_lock lk(mtx_);
        excludes = exclude_folders_;
        depth = max_depth_;
        previous = images_;
        no_tags = no_tag_folders_;
        canonical = canonical_ids_;
        aliases = image_id_aliases_;
        source_aliases = source_path_aliases_;
    }

    std::unordered_map<std::string, const ImageItem*> old_by_id, old_by_path;
    old_by_id.reserve(previous.size());
    old_by_path.reserve(previous.size());
    for (const auto& im : previous) {
        old_by_id.emplace(im.id, &im);
        old_by_path.emplace(im.path, &im);
    }
    std::unordered_set<std::string> excluded;
    for (const auto& folder : excludes) excluded.insert(to_lower_ascii(normalize_tag(folder)));
    std::unordered_set<std::string> no_tag_keys;
    for (const auto& folder : no_tags) no_tag_keys.insert(to_lower_ascii(folder));

    const auto skip_folder = [&](const auto& name) {
        return name.starts_with('.') || name.starts_with('$') || name == "node_modules" || excluded.contains(name);
    };
    const auto filter_prefix = norm_filter + "/";
    const auto in_scope = [&](const ImageItem& im) {
        return norm_filter.empty() || im.folder == norm_filter || im.folder.starts_with(filter_prefix);
    };

    const auto effective_depth = depth > 0 ? depth : 6;
    const auto root_modified = norm_filter.empty() ? fs::last_write_time(paths_.source_root) : fs::file_time_type{};
    auto scan_root = paths_.source_root;
    int folder_depth = 0;
    bool scan_exists = true;
    for (const auto& part : path_from_utf8(norm_filter)) {
        scan_root /= part;
        const auto type = fs::symlink_status(scan_root);
        if (fs::is_symlink(type)) throw std::runtime_error("Invalid folder filter");
        if (!fs::is_directory(type)) {
            scan_exists = false;
            break;
        }
        if (++folder_depth > effective_depth || skip_folder(to_lower_ascii(utf8_path(part)))) {
            ++res.skipped_folders;
            scan_exists = false;
            break;
        }
    }
    std::vector<std::pair<std::string, std::string>> files;
    std::vector<std::string> skipped_messages;
    std::error_code walk_ec;
    for (auto it = scan_exists ? fs::recursive_directory_iterator(scan_root, fs::directory_options::skip_permission_denied, walk_ec)
                               : fs::recursive_directory_iterator();
         !walk_ec && it != fs::recursive_directory_iterator(); ) {
        std::error_code type_ec;
        const auto name = to_lower_ascii(utf8_path(it->path().filename()));
        const auto type = it->symlink_status(type_ec);
        if (type_ec) {
            ++res.skipped_folders;
            const auto rel = utf8_path(it->path().lexically_relative(paths_.source_root));
            const auto msg = "skip unreadable path " + rel + ": " + type_ec.message();
            skipped_messages.push_back(msg);
            sakura::util::log_error("scan", msg);
            it.disable_recursion_pending();
        } else if (fs::is_symlink(type)) {
            it.disable_recursion_pending();
        } else if (fs::is_directory(type)) {
            if (folder_depth + it.depth() >= effective_depth || skip_folder(name)) {
                it.disable_recursion_pending();
                ++res.skipped_folders;
            } else {
                std::error_code probe_ec;
                (void)fs::directory_iterator(it->path(), probe_ec);
                if (probe_ec) {
                    ++res.skipped_folders;
                    const auto rel = utf8_path(it->path().lexically_relative(paths_.source_root));
                    const auto msg = "skip unreadable folder " + rel + ": " + probe_ec.message();
                    skipped_messages.push_back(msg);
                    sakura::util::log_error("scan", msg);
                    it.disable_recursion_pending();
                }
            }
        } else if (fs::is_regular_file(type) && !name.starts_with('.')) {
            auto relative = utf8_path(it->path().lexically_relative(paths_.source_root));
            if (img::is_supported_image_ext(relative)) {
                files.emplace_back(to_lower_ascii(relative), std::move(relative));
            }
        }
        it.increment(walk_ec);
        if (walk_ec) {
            ++res.skipped_folders;
            const auto msg = std::string("directory walk error: ") + walk_ec.message();
            skipped_messages.push_back(msg);
            sakura::util::log_error("scan", msg);
            break;
        }
    }
    if (!skipped_messages.empty()) {
        std::unique_lock lk(mtx_);
        for (const auto& msg : skipped_messages) {
            scan_log_.push_back("[" + now_utc_iso() + "] " + msg);
            if (scan_log_.size() > 50) scan_log_.erase(scan_log_.begin());
        }
    }
    if (norm_filter.empty() && files.empty() && !previous.empty() && !force_full)
        throw std::runtime_error("Empty gallery scan refused. Check the mount before forcing a full scan.");
    std::sort(files.begin(), files.end());
    scan_total_.store(static_cast<int>(files.size()));

    const auto observed = now_utc_iso();
    std::vector<ImageItem> next_images;
    next_images.reserve(files.size());
    std::unordered_set<std::string> scanned_ids;
    scanned_ids.reserve(files.size());
    int scanned_count = 0;
    for (const auto& [_, relative] : files) {
        if (stop_requested_.load()) throw std::runtime_error("Scan cancelled during shutdown");
        scan_current_.store(++scanned_count);
        const auto path = paths_.source_root / path_from_utf8(relative);
        const auto size = static_cast<int64_t>(fs::file_size(path));
        const auto mtime = fs::last_write_time(path);
        const auto modified = modified_utc(mtime);
        const auto previous_at_path = old_by_path.find(relative);
        const auto old = previous_at_path == old_by_path.end() ? nullptr : previous_at_path->second;
        const bool unchanged = canonical && !force_full && old && old->size == size &&
                               old->modified_utc.substr(0, 19) == modified.substr(0, 19);
        const auto full = utf8_path(path);
        auto id = unchanged ? old->id : crypto::sha256_file_prefix16_hex(full);
        if (id.empty()) throw std::runtime_error("Could not fingerprint " + relative);
        // 早期 C++ 索引使用全文件 ID。只有确认文件内容相同才迁移引用。
        if (!canonical && old && old->size == size && old->id != id &&
            crypto::legacy_full_file_hash(full) == old->id) {
            aliases[old->id] = id;
            source_aliases[old->path] = id;
            old_by_id.emplace(id, old);
        }
        if (!scanned_ids.insert(id).second) {
            ++res.duplicates;
            continue;
        }

        const auto same_content = old_by_id.find(id);
        const bool added = same_content == old_by_id.end();
        ImageItem im;
        if (!added) im = *same_content->second;
        else if (old) im = *old;
        else im.added_utc = observed;
        const auto old_folder = im.folder;

        if (added || im.width <= 0 || im.height <= 0) {
            const auto info = img::probe_image(full);
            im.width = info.width;
            im.height = info.height;
            im.orientation = info.orientation;
        }
        if (fs::file_size(path) != static_cast<uintmax_t>(size) || fs::last_write_time(path) != mtime) {
            throw std::runtime_error("Image changed during scan: " + relative);
        }

        im.id = std::move(id);
        im.path = relative;
        const auto slash = relative.rfind('/');
        im.folder = slash == std::string::npos ? "未分类" : relative.substr(0, slash);
        im.size = size;
        im.modified_utc = unchanged ? old->modified_utc : modified;
        im.observed_utc = observed;

        if (!added && old_folder != im.folder) {
            sync_scan_folder_tags(im, no_tag_keys, core::folder_tags(old_folder));
        } else if (added || slash != relative.find('/')) {
            sync_scan_folder_tags(im, no_tag_keys);
        }
        next_images.push_back(std::move(im));
    }

    std::unique_lock lk(mtx_);
    if (exclude_folders_ != excludes || max_depth_ != depth || no_tag_folders_ != no_tags ||
        (norm_filter.empty() && fs::last_write_time(paths_.source_root) != root_modified)) {
        throw std::runtime_error("Gallery changed during scan");
    }

    // 局部扫描沿用范围外的实时记录，内容重复时保留其原有路径。
    std::vector<ImageItem> merged_images;
    merged_images.reserve(next_images.size() + (norm_filter.empty() ? 0 : images_.size()));
    std::unordered_map<std::string, size_t> next_index;
    for (const auto& live : images_) {
        if ((!in_scope(live) || (!old_by_id.contains(live.id) && !scanned_ids.contains(live.id))) &&
            next_index.emplace(live.id, merged_images.size()).second) {
            merged_images.push_back(live);
        }
    }
    for (auto& im : next_images) {
        const auto snapshot = old_by_id.find(im.id);
        const auto* prev = snapshot == old_by_id.end() ? nullptr : snapshot->second;
        const auto* live = find_image_locked(im.id);
        if (!live && prev && prev->id != im.id) live = find_image_locked(prev->id);
        if (prev && !live) continue;

        const bool moved = live && prev && (live->path != prev->path || live->folder != prev->folder);
        const auto [position, inserted] = next_index.emplace(im.id, merged_images.size());
        if (!inserted) {
            if (moved) merged_images[position->second].observed_utc = observed;
            ++res.duplicates;
            continue;
        }
        if (moved) {
            auto id = std::move(im.id);
            im = *live;
            im.id = std::move(id);
            im.observed_utc = observed;
        } else if (live) {
            if (!prev || live->tags != prev->tags) {
                im.tags = live->tags;
                if (prev && prev->folder != im.folder) {
                    sync_scan_folder_tags(im, no_tag_keys, core::folder_tags(prev->folder));
                }
            }
            if (!prev || live->visible != prev->visible) im.visible = live->visible;
            if (!prev || live->source_url != prev->source_url) im.source_url = live->source_url;
            if (!prev || live->autotag_checked_utc != prev->autotag_checked_utc) {
                im.autotag_checked_utc = live->autotag_checked_utc;
            }
            if (!prev || live->pixiv_id != prev->pixiv_id) im.pixiv_id = live->pixiv_id;
            if (!prev || live->danbooru_id != prev->danbooru_id) im.danbooru_id = live->danbooru_id;
            if (!prev || live->artist != prev->artist) im.artist = live->artist;
            if (!prev || live->extra_folders != prev->extra_folders) im.extra_folders = live->extra_folders;
        }
        if (!prev && !live) ++res.added;
        merged_images.push_back(std::move(im));
    }
    std::sort(merged_images.begin(), merged_images.end(), [](const auto& a, const auto& b) { return a.path < b.path; });
    std::unordered_set<std::string> active_tags;
    for (size_t i = 0; i < merged_images.size(); ++i) {
        const auto& im = merged_images[i];
        next_index.at(im.id) = i;
        for (const auto& tag : im.tags) active_tags.insert(to_lower_ascii(tag));
    }
    auto extra_tags = extra_tags_;
    std::erase_if(extra_tags, [&](const auto& tag) { return !active_tags.insert(to_lower_ascii(tag)).second; });
    for (const auto& im : previous) {
        if (in_scope(im) && !next_index.contains(im.id) && !aliases.contains(im.id)) ++res.removed;
    }
    res.total = static_cast<int>(merged_images.size());
    res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    res.finished_utc = now_utc_iso();

    const bool next_canonical = canonical || norm_filter.empty();
    const auto doc = build_library_doc(merged_images, extra_tags, revision_ + 1, res.finished_utc, next_canonical,
                                       aliases, source_aliases);
    write_json_atomic(paths_.data_dir / "library.json", doc);
    canonical_ids_ = next_canonical;
    image_id_aliases_ = std::move(aliases);
    source_path_aliases_ = std::move(source_aliases);
    images_ = std::move(merged_images);
    id_to_idx_ = std::move(next_index);
    if (!canonical) {
        apply_image_aliases_locked();
        rebuild_like_index_locked();
    }
    if (res.removed > 0) {
        prune_orphan_likes_locked();
        if (phash_groups_.is_array()) {
            std::unordered_set<std::string> stale;
            for (const auto& group : phash_groups_) {
                if (!group.contains("items") || !group["items"].is_array()) continue;
                for (const auto& item : group["items"]) {
                    const auto iid = item.value("id", "");
                    if (!iid.empty() && !id_to_idx_.contains(iid)) stale.insert(iid);
                }
            }
            if (!stale.empty()) prune_phash_groups_locked(stale);
        }
    }
    extra_tags_ = std::move(extra_tags);
    ++revision_;
    last_index_utc_ = res.finished_utc;
    last_scan_ = res;
    scan_log_.push_back("[" + res.finished_utc + "] indexed=" + std::to_string(res.total) +
                        " added=" + std::to_string(res.added) + " removed=" + std::to_string(res.removed));
    if (scan_log_.size() > 50) scan_log_.erase(scan_log_.begin());
    return res;
}

static bool has_file_bytes(const fs::path& path) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    return !ec && size > 0;
}

std::string Store::render_thumbnail(const fs::path& source, const fs::path& target, int width, bool blur, bool webp, bool* timed_out) {
    if (timed_out) *timed_out = false;
    // 热命中直接返回，不进生成闸门（亚毫秒级）
    if (has_file_bytes(target)) return utf8_path(target);
    {
        // 限制同时冷解码/编码张数（最多 2 张并发），并限制排队等待 5s 避免拖垮 HTTP 工作线程池
        std::unique_lock lk(thumb_mtx_);
        if (!thumb_done_.wait_for(lk, std::chrono::seconds(5),
                                  [&] { return !thumb_running_.contains(target) && thumb_gen_active_ < 2; })) {
            if (timed_out) *timed_out = true;
            return "";
        }
        if (has_file_bytes(target)) return utf8_path(target);
        if (!has_file_bytes(source)) return "";
        thumb_running_.insert(target);
        ++thumb_gen_active_;
    }
    const struct FinishThumbnail {
        Store& store;
        const fs::path& target;
        ~FinishThumbnail() {
            {
                std::lock_guard lk(store.thumb_mtx_);
                store.thumb_running_.erase(target);
                --store.thumb_gen_active_;
            }
            store.thumb_done_.notify_all();
        }
    } finish{*this, target};
    const int q = webp
        ? (width <= 160 ? 64 : (width <= 240 ? 68 : (width <= 320 ? 70 : (width <= 480 ? 74 : (width <= 960 ? 80 : 84)))))
        : (width <= 160 ? 70 : (width <= 240 ? 74 : (width <= 320 ? 76 : (width <= 480 ? 78 : 84))));
    const bool ok = webp
        ? img::generate_thumbnail_webp(utf8_path(source), utf8_path(target), width, q, blur)
        : img::generate_thumbnail_jpeg(utf8_path(source), utf8_path(target), width, q, blur);
    if (ok) return utf8_path(target);
    return blur ? "" : utf8_path(source);
}

std::string Store::ensure_thumbnail(const std::string& id, int width, bool blur, bool webp, bool* timed_out) {
    if (timed_out) *timed_out = false;
    static const int kAllowed[] = {160, 240, 320, 480, 960, 1600};
    int w = 480;
    for (int aw : kAllowed) {
        if (width <= aw) { w = aw; break; }
        w = aw;
    }
    std::string rel;
    {
        std::shared_lock lk(mtx_);
        auto it = id_to_idx_.find(id);
        if (it == id_to_idx_.end()) return "";
        rel = images_[it->second].path;
    }
    const std::string ext = webp ? ".webp" : ".jpg";
    const auto filename = (blur ? "blur-" : "") + std::to_string(w) + ext;
    if (!webp) {
        const auto legacy = paths_.thumbs_dir / (id + "-" + filename);
        if (has_file_bytes(legacy)) return utf8_path(legacy);
    }
    const auto dst = paths_.thumbs_dir / id / filename;
    return render_thumbnail(paths_.source_root / path_from_utf8(rel), dst, w, blur, webp, timed_out);
}

std::string Store::ensure_background(const std::string& bg_id, int width, bool webp, bool* timed_out) {
    if (timed_out) *timed_out = false;
    if (bg_id.empty() ||
        bg_id.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ_-") != std::string::npos) {
        return "";
    }
    static const int kAllowedBg[] = {480, 960, 1600, 1920};
    int w = 1920;
    if (width > 0) {
        for (int aw : kAllowedBg) {
            if (width <= aw) { w = aw; break; }
            w = aw;
        }
    }
    fs::path src;
    {
        std::shared_lock lk(mtx_);
        for (const auto& b : backgrounds_) {
            if (b.id == bg_id) {
                if (!b.file_name.empty()) src = paths_.bg_dir / path_from_utf8(b.file_name);
                if (!has_file_bytes(src) && !b.source_path.empty()) {
                    src = paths_.source_root / path_from_utf8(b.source_path);
                }
                break;
            }
        }
    }
    if (src.empty()) return "";
    const std::string ext = webp ? ".webp" : ".jpg";
    const auto dst = paths_.thumbs_dir / "_bg" / (bg_id + "_" + std::to_string(w) + ext);
    return render_thumbnail(src, dst, w, false, webp, timed_out);
}

fs::path Store::pending_upload_path(const std::string& name) const {
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) return {};
    const auto file = path_from_utf8(name);
    const auto preferred = paths_.review_uploads_dir / file;
    if (fs::exists(preferred)) return preferred;
    return paths_.data_dir / "review-uploads" / file;
}

bool image_allowed_by_rating(const ImageItem& it,
                             bool unrestricted,
                             const std::unordered_set<std::string>& allowed) {
    if (unrestricted) return true;
    const bool allow_all = allowed.count("all_ages") > 0;
    const bool allow_r18 = allowed.count("r18") > 0;
    const bool allow_ai = allowed.count("ai") > 0;
    const bool allow_coser = allowed.count("coser") > 0;
    bool is_r18 = false, is_ai = false, is_coser = false;
    for (const auto& t : it.tags) {
        const auto low = to_lower_ascii(t);
        if (low == "r18") is_r18 = true;
        else if (low == "ai") is_ai = true;
        else if (low == "coser" || low == "cos") is_coser = true;
    }
    if (is_r18 && !allow_r18) return false;
    if (is_ai && !allow_ai) return false;
    if (is_coser && !allow_coser) return false;
    if (!is_r18) {
        if (allow_all) return true;
        return (is_ai && allow_ai) || (is_coser && allow_coser);
    }
    return true;
}

void Store::rebuild_like_index_locked() {
    like_counts_.clear();
    for (const auto& u : users_) {
        if (u.banned) continue;
        std::unordered_set<std::string_view> distinct;
        for (const auto& lid : u.liked_ids) {
            if (distinct.insert(lid).second) ++like_counts_[lid];
        }
    }
}

int Store::image_likes_locked(const std::string& image_id) const {
    const auto it = like_counts_.find(image_id);
    return it == like_counts_.end() ? 0 : it->second;
}

bool Store::user_liked_locked(const UserAccount* user, const std::string& image_id) const {
    if (!user) return false;
    for (const auto& lid : user->liked_ids) {
        if (lid == image_id) return true;
    }
    return false;
}

json Store::image_to_card_locked(const ImageItem& it, const UserAccount* user,
                                  bool bypass_locks,
                                  const std::unordered_set<std::string>& unlocked_folders) const {
    json card = {
        {"id", it.id},
        {"name", it.file_name()},
        {"folder", it.folder},
        {"tags", it.tags},
        {"w", it.width},
        {"h", it.height},
        {"size", it.size},
        {"modifiedUtc", it.modified_utc},
        {"visible", it.visible},
        {"aspect", it.aspect()},
        {"thumb", "/img/" + it.id + "/480.jpg"},
        {"medium", "/img/" + it.id + "/960.jpg"},
        {"small", "/img/" + it.id + "/160.jpg"},
        {"full", "/img/" + it.id},
        {"likes", image_likes_locked(it.id)},
        {"liked", user_liked_locked(user, it.id)},
    };
    if (!it.extra_folders.empty()) {
        if (bypass_locks || folder_locks_.empty()) {
            card["extraFolders"] = it.extra_folders;
        } else {
            json visible_extras = json::array();
            for (const auto& ef : it.extra_folders) {
                if (is_folder_allowed_for_viewer_locked(ef, false, unlocked_folders)) {
                    visible_extras.push_back(ef);
                }
            }
            if (!visible_extras.empty()) card["extraFolders"] = std::move(visible_extras);
        }
    }
    if (!it.autotag_checked_utc.empty()) card["autotagCheckedUtc"] = it.autotag_checked_utc;
    add_image_source_fields(card, it);
    return card;
}

static bool matches_folder_any(const ImageItem& im, const std::string& filter_folder) {
    if (filter_folder.empty()) return true;
    const auto fkey = to_lower_ascii(filter_folder);
    const auto matches = [&](const std::string& folder) {
        const auto cur = to_lower_ascii(folder);
        return cur == fkey ||
               (cur.size() > fkey.size() && cur.starts_with(fkey) && cur[fkey.size()] == '/');
    };
    return matches(im.folder) || std::any_of(im.extra_folders.begin(), im.extra_folders.end(), matches);
}

bool Store::is_series_folder_locked(const std::string& folder) const {
    if (series_folders_.empty()) return false;
    const auto key = to_lower_ascii(folder);
    return std::any_of(series_folders_.begin(), series_folders_.end(), [&](const auto& series) {
        const auto prefix = to_lower_ascii(series);
        return key == prefix ||
               (key.size() > prefix.size() && key.starts_with(prefix) && key[prefix.size()] == '/');
    });
}

static bool image_is_untagged(const ImageItem& im) {
    std::unordered_set<std::string> folder_keys;
    for (const auto& tag : core::folder_tags(im.folder)) folder_keys.insert(to_lower_ascii(tag));
    return std::all_of(im.tags.begin(), im.tags.end(), [&](const auto& tag) {
        return folder_keys.contains(to_lower_ascii(tag)) || core::is_display_category_tag(tag);
    });
}

bool Store::image_is_untagged_locked(const ImageItem& im) const {
    return image_is_untagged(im);
}

using TagVocabIndex = std::unordered_multimap<std::string, const TagVocabEntry*>;

static bool matches_query_with_vocab(const ImageItem& it, const QueryParams& qp,
                                     const TagVocabIndex& vocab) {
    if (!qp.include_hidden && !it.visible) return false;
    if (qp.visibility_filter == "hidden" && it.visible) return false;
    if (qp.visibility_filter == "public" && !it.visible) return false;
    if (!matches_folder_any(it, qp.folder)) return false;
    if (qp.no_source && (!it.source_url.empty() || !it.pixiv_id.empty() || !it.danbooru_id.empty())) return false;
    if (qp.only_untagged && !image_is_untagged(it)) return false;
    if (!qp.orientation.empty()) {
        if (it.width <= 0 || it.height <= 0) return false;
        constexpr double landscape_min = 1.05;
        constexpr double portrait_max = 1.0 / landscape_min;
        const double ratio = static_cast<double>(it.width) / it.height;
        if (qp.orientation == "landscape" && ratio <= landscape_min) return false;
        if (qp.orientation == "portrait" && ratio >= portrait_max) return false;
        if (qp.orientation == "square" && (ratio < portrait_max || ratio > landscape_min)) return false;
    }
    const int long_edge = std::max(it.width, it.height);
    if (qp.min_res == "2k" && long_edge < 2048) return false;
    if (qp.min_res == "4k" && long_edge < 3840) return false;

    auto has_tag = [&](const std::string& needle) {
        std::string nl = to_lower_ascii(needle);
        for (const auto& t : it.tags) {
            if (to_lower_ascii(t) == nl) return true;
        }
        return false;
    };
    if (qp.rating_scope == "all_ages" && std::any_of(it.tags.begin(), it.tags.end(), is_display_category_tag)) return false;
    if (qp.rating_scope == "R18" && !has_tag("R18")) return false;
    if (qp.rating_scope == "AI" && !has_tag("AI")) return false;
    if (qp.rating_scope == "Coser" && !has_tag("Coser") && !has_tag("cos")) return false;
    if (qp.tag_mode == "or" && !qp.include_tags.empty()) {
        if (std::none_of(qp.include_tags.begin(), qp.include_tags.end(), [&](const auto& tag) {
            return !tag.empty() && has_tag(tag);
        })) return false;
    } else {
        for (const auto& inc : qp.include_tags) {
            if (!inc.empty() && !has_tag(inc)) return false;
        }
    }
    for (const auto& exc : qp.exclude_tags) {
        if (!exc.empty() && has_tag(exc)) return false;
    }

    if (!qp.q.empty()) {
        std::istringstream iss(qp.q);
        std::string tok;
        std::string name_l = to_lower_ascii(it.file_name());
        std::string folder_l = to_lower_ascii(it.folder);
        while (iss >> tok) {
            bool neg = false;
            if (!tok.empty() && tok[0] == '-') {
                neg = true;
                tok.erase(0, 1);
            }
            if (tok.empty()) continue;
            std::string tl = to_lower_ascii(tok);
            bool hit = (name_l.find(tl) != std::string::npos) || (folder_l.find(tl) != std::string::npos);
            if (!hit) {
                auto matches_text = [&](const std::string& text) {
                    return to_lower_ascii(text).find(tl) != std::string::npos;
                };
                hit = std::any_of(it.tags.begin(), it.tags.end(), [&](const auto& tag) {
                    const auto key = to_lower_ascii(tag);
                    if (key.find(tl) != std::string::npos) return true;
                    auto [first, last] = vocab.equal_range(key);
                    for (; first != last; ++first) {
                        const auto& entry = *first->second;
                        if (matches_text(entry.zh) || matches_text(entry.en) ||
                            std::any_of(entry.aliases.begin(), entry.aliases.end(), matches_text)) return true;
                    }
                    return false;
                });
            }
            if (neg && hit) return false;
            if (!neg && !hit) return false;
        }
    }
    return true;
}

bool matches_query(const ImageItem& it, const QueryParams& qp) {
    return matches_query_with_vocab(it, qp, {});
}

const UserAccount* Store::find_user_locked(std::string_view user_id) const {
    if (user_id.empty()) return nullptr;
    const auto user = std::find_if(users_.begin(), users_.end(), [&](const auto& account) {
        return account.id == user_id;
    });
    return user == users_.end() ? nullptr : &*user;
}

UserAccount* Store::find_user_locked(std::string_view user_id) {
    return const_cast<UserAccount*>(static_cast<const Store*>(this)->find_user_locked(user_id));
}

std::vector<const ImageItem*> Store::matching_images_locked(const QueryParams& qp, const UserAccount* user) const {
    std::unordered_set<std::string_view> liked_ids;
    if (qp.liked_only) {
        if (!user || user->liked_ids.empty()) return {};
        liked_ids.insert(user->liked_ids.begin(), user->liked_ids.end());
    }

    TagVocabIndex vocab;
    if (!qp.q.empty()) {
        for (const auto& entry : tag_vocab_) {
            vocab.emplace(to_lower_ascii(entry.key), &entry);
            for (const auto& alias : entry.aliases) vocab.emplace(to_lower_ascii(alias), &entry);
        }
    }

    std::vector<const ImageItem*> matched;
    matched.reserve(images_.size());
    for (const auto& im : images_) {
        if (qp.liked_only && !liked_ids.contains(im.id)) continue;
        if (qp.exclude_series && is_series_folder_locked(im.folder)) continue;
        if (qp.exclude_locked_folders && is_folder_locked_locked(im.folder)) continue;
        if (!image_allowed_by_folder_locks_locked(im, qp.bypass_folder_locks, qp.unlocked_folders)) continue;
        if (!image_allowed_by_rating(im, qp.unrestricted_rating, qp.allowed_ratings)) continue;
        if (!matches_query_with_vocab(im, qp, vocab)) continue;
        if (!qp.folder.empty() && !qp.bypass_folder_locks && !folder_locks_.empty()) {
            const auto matches_path = [&](const std::string& folder) {
                return folder == qp.folder ||
                       (folder.size() > qp.folder.size() && folder.starts_with(qp.folder) &&
                        folder[qp.folder.size()] == '/');
            };
            const bool primary_hit = matches_path(im.folder);
            const bool visible_extra_hit = std::any_of(im.extra_folders.begin(), im.extra_folders.end(), [&](const auto& ef) {
                return matches_path(ef) && is_folder_allowed_for_viewer_locked(ef, false, qp.unlocked_folders);
            });
            if (!primary_hit && !visible_extra_hit) continue;
        }
        matched.push_back(&im);
    }
    return matched;
}

std::vector<std::string> Store::matching_image_ids_locked(const QueryParams& qp) const {
    const auto matched = matching_images_locked(qp);
    std::vector<std::string> ids;
    ids.reserve(matched.size());
    for (const auto* im : matched) ids.push_back(im->id);
    return ids;
}

json Store::query_images(const QueryParams& qp, const std::string& user_id) {
    std::shared_lock lk(mtx_);
    const auto* user = find_user_locked(user_id);
    auto matched = matching_images_locked(qp, user);

    const auto natural_order = [](const ImageItem* a, const ImageItem* b) {
        const auto name_a = a->file_name();
        const auto name_b = b->file_name();
        return name_a == name_b ? a->id < b->id : natural_less(name_a, name_b);
    };
    struct SeriesGroup {
        const ImageItem* cover;
        size_t count;
    };
    std::unordered_map<std::string_view, SeriesGroup> series;
    if (qp.collapse_series) {
        for (const auto* im : matched) {
            if (!is_series_folder_locked(im->folder)) continue;
            auto& group = series.try_emplace(im->folder, SeriesGroup{im, 0}).first->second;
            ++group.count;
            if (natural_order(im, group.cover)) group.cover = im;
        }
        std::erase_if(matched, [&](const auto* im) {
            const auto group = series.find(im->folder);
            return group != series.end() && group->second.cover != im;
        });
    }

    if (qp.sort == "random") {
        uint64_t s = qp.seed ? qp.seed : 1;
        for (size_t i = matched.size(); i > 1; --i) {
            s = s * 6364136223846793005ULL + 1442695040888963407ULL;
            size_t j = static_cast<size_t>((s >> 32) % i);
            std::swap(matched[i - 1], matched[j]);
        }
    } else if (qp.sort == "oldest") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            return a->modified_utc < b->modified_utc;
        });
    } else if (qp.sort == "name") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            return a->file_name() < b->file_name();
        });
    } else if (qp.sort == "natural") {
        std::sort(matched.begin(), matched.end(), natural_order);
    } else if (qp.sort == "likes") {
        std::sort(matched.begin(), matched.end(), [&](const ImageItem* a, const ImageItem* b) {
            const int likes_a = image_likes_locked(a->id);
            const int likes_b = image_likes_locked(b->id);
            if (likes_a != likes_b) return likes_a > likes_b;
            return a->modified_utc > b->modified_utc;
        });
    } else if (qp.sort == "added") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            if (a->added_utc != b->added_utc) return a->added_utc > b->added_utc;
            return a->modified_utc > b->modified_utc;
        });
    } else if (qp.sort == "size") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            return a->size > b->size;
        });
    } else if (qp.sort == "largest") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            return static_cast<int64_t>(a->width) * a->height > static_cast<int64_t>(b->width) * b->height;
        });
    } else if (qp.sort == "folder") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            if (a->folder != b->folder) return a->folder < b->folder;
            return a->file_name() < b->file_name();
        });
    } else if (qp.sort == "fewest_tags") {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            if (a->tags.size() != b->tags.size()) return a->tags.size() < b->tags.size();
            return a->modified_utc > b->modified_utc;
        });
    } else {
        std::sort(matched.begin(), matched.end(), [](const ImageItem* a, const ImageItem* b) {
            return a->modified_utc > b->modified_utc;
        });
    }

    int page_size = std::clamp(qp.page_size, 1, qp.max_page_size);
    int total = static_cast<int>(matched.size());
    int page_count = std::max(1, (total + page_size - 1) / page_size);
    int page = std::clamp(qp.page, 1, page_count);
    size_t start = static_cast<size_t>((page - 1) * page_size);
    size_t end = std::min(matched.size(), start + static_cast<size_t>(page_size));

    json items = json::array();
    for (size_t i = start; i < end; ++i) {
        const auto& im = *matched[i];
        auto card = image_to_card_locked(im, user, qp.bypass_folder_locks, qp.unlocked_folders);
        if (const auto group = series.find(im.folder); group != series.end()) {
            card["seriesFolder"] = im.folder;
            card["seriesCount"] = group->second.count;
        }
        items.push_back(std::move(card));
    }

    return {
        {"total", total},
        {"page", page},
        {"pageSize", page_size},
        {"pageCount", page_count},
        {"seed", qp.seed},
        {"sort", qp.sort},
        {"folder", nullable_string(qp.folder)},
        {"authenticated", user != nullptr},
        {"items", items},
    };
}

json Store::list_tags(bool include_hidden, bool unrestricted,
                      const std::unordered_set<std::string>& allowed,
                      const std::string& q_filter, bool include_extra, size_t max_items,
                      bool bypass_locks, const std::unordered_set<std::string>& unlocked_folders) {
    std::shared_lock lk(mtx_);
    return list_tags_locked(include_hidden, unrestricted, allowed, q_filter, include_extra, max_items, bypass_locks, unlocked_folders);
}

json Store::tag_vocab_locked(bool admin) const {
    json entries = json::array();
    if (!admin) {
        for (const auto& entry : tag_vocab_) entries.push_back(tag_vocab_display(entry));
        return {{"entries", std::move(entries)}};
    }

    struct TagCount {
        std::string name;
        size_t count = 0;
        const TagVocabEntry* vocab = nullptr;
    };
    std::map<std::string, TagCount> counts;
    for (const auto& image : images_) {
        for (const auto& tag : image.tags) {
            ++counts.try_emplace(to_lower_ascii(tag), TagCount{tag}).first->second.count;
        }
    }
    for (const auto& tag : extra_tags_) counts.try_emplace(to_lower_ascii(tag), TagCount{tag});
    for (const auto& entry : tag_vocab_) counts[to_lower_ascii(entry.key)].vocab = &entry;

    for (const auto& [_, tag] : counts) {
        json entry = tag.vocab ? *tag.vocab : TagVocabEntry{tag.name, {}, {}, {}, {}, {}};
        entry["count"] = tag.count;
        entry["inVocab"] = tag.vocab != nullptr;
        entries.push_back(std::move(entry));
    }
    return {{"entries", std::move(entries)}};
}

using TagCounts = std::map<std::string, std::pair<std::string, size_t>>;

static json serialize_tag_counts(const TagCounts& counts, const std::vector<TagVocabEntry>& vocab,
                                 const std::string& q_filter, size_t max_items) {
    const auto ql = to_lower_ascii(q_filter);
    std::unordered_map<std::string, const TagVocabEntry*> vocab_by_key;
    for (const auto& entry : vocab) vocab_by_key.emplace(to_lower_ascii(entry.key), &entry);

    json out = json::array();
    for (const auto& [key, tag] : counts) {
        const auto& [name, count] = tag;
        const auto it = vocab_by_key.find(key);
        if (!ql.empty() && key.find(ql) == std::string::npos) {
            if (it == vocab_by_key.end()) continue;
            const auto& entry = *it->second;
            const auto matches = [&](const auto& text) { return to_lower_ascii(text).find(ql) != std::string::npos; };
            if (!matches(entry.zh) && !matches(entry.en) &&
                std::none_of(entry.aliases.begin(), entry.aliases.end(), matches)) continue;
        }
        json entry = {{"name", name}, {"count", count}};
        if (it != vocab_by_key.end()) {
            entry["zh"] = it->second->zh;
            entry["en"] = it->second->en;
            entry["category"] = it->second->category;
        }
        out.push_back(std::move(entry));
        if (max_items > 0 && out.size() >= max_items) break;
    }
    return out;
}

bool Store::is_site_locked_locked() const {
    return settings_.site_access_mode == "password" &&
           !settings_.site_access_password_hash.empty() &&
           !settings_.site_access_salt.empty() &&
           !settings_.site_access_version.empty();
}

bool Store::is_site_locked() const {
    std::shared_lock lk(mtx_);
    return is_site_locked_locked();
}

const FolderLock* Store::find_folder_lock_locked(std::string_view folder) const {
    const auto key = to_lower_ascii(std::string(folder));
    for (const auto& lock : folder_locks_) {
        if (to_lower_ascii(lock.folder) == key) return &lock;
    }
    return nullptr;
}

FolderLock* Store::find_folder_lock_locked(std::string_view folder) {
    return const_cast<FolderLock*>(static_cast<const Store*>(this)->find_folder_lock_locked(folder));
}

const FolderLock* Store::matching_folder_lock_locked(std::string_view folder) const {
    if (folder.empty() || folder_locks_.empty()) return nullptr;
    const auto key = to_lower_ascii(std::string(folder));
    const FolderLock* best = nullptr;
    for (const auto& lock : folder_locks_) {
        const auto lkey = to_lower_ascii(lock.folder);
        if (key == lkey || (key.size() > lkey.size() && key.starts_with(lkey) && key[lkey.size()] == '/')) {
            if (!best || lkey.size() > to_lower_ascii(best->folder).size()) best = &lock;
        }
    }
    return best;
}

bool Store::is_folder_locked_locked(std::string_view folder) const {
    return matching_folder_lock_locked(folder) != nullptr;
}

bool Store::is_folder_allowed_for_viewer_locked(
    std::string_view folder, bool bypass, const std::unordered_set<std::string>& unlocked_folders) const {
    if (bypass || folder_locks_.empty()) return true;
    const auto key = to_lower_ascii(std::string(folder));
    for (const auto& lock : folder_locks_) {
        const auto lkey = to_lower_ascii(lock.folder);
        if (key == lkey || (key.size() > lkey.size() && key.starts_with(lkey) && key[lkey.size()] == '/')) {
            if (!unlocked_folders.contains(lkey)) return false;
        }
    }
    return true;
}

bool Store::image_allowed_by_folder_locks_locked(
    const ImageItem& im, bool bypass, const std::unordered_set<std::string>& unlocked_folders) const {
    return is_folder_allowed_for_viewer_locked(im.folder, bypass, unlocked_folders);
}

json Store::list_tags_locked(bool include_hidden, bool unrestricted,
                             const std::unordered_set<std::string>& allowed,
                             const std::string& q_filter, bool include_extra, size_t max_items,
                             bool bypass_locks, const std::unordered_set<std::string>& unlocked_folders) const {
    TagCounts counts;
    for (const auto& im : images_) {
        if (!include_hidden && !im.visible) continue;
        if (!image_allowed_by_folder_locks_locked(im, bypass_locks, unlocked_folders)) continue;
        if (!image_allowed_by_rating(im, unrestricted, allowed)) continue;
        for (const auto& tag : im.tags) {
            ++counts.try_emplace(to_lower_ascii(tag), tag, 0).first->second.second;
        }
    }
    if (include_extra) {
        for (const auto& tag : extra_tags_) counts.try_emplace(to_lower_ascii(tag), tag, 0);
    }
    return serialize_tag_counts(counts, tag_vocab_, q_filter, max_items);
}

json Store::list_tags_for_query(const QueryParams& qp, const std::string& user_id,
                                const std::string& q_filter, size_t max_items) const {
    std::shared_lock lk(mtx_);
    TagCounts counts;
    for (const auto* im : matching_images_locked(qp, find_user_locked(user_id))) {
        for (const auto& tag : im->tags) {
            ++counts.try_emplace(to_lower_ascii(tag), tag, 0).first->second.second;
        }
    }
    return serialize_tag_counts(counts, tag_vocab_, q_filter, max_items);
}

json Store::list_folders(bool include_hidden, bool unrestricted,
                         const std::unordered_set<std::string>& allowed,
                         bool bypass_locks, const std::unordered_set<std::string>& unlocked_folders) {
    std::shared_lock lk(mtx_);
    std::unordered_map<std::string, int> counts;
    for (const auto& im : images_) {
        if (!include_hidden && !im.visible) continue;
        if (!image_allowed_by_folder_locks_locked(im, bypass_locks, unlocked_folders)) continue;
        if (!image_allowed_by_rating(im, unrestricted, allowed)) continue;
        std::unordered_set<std::string> folders;
        const auto collect = [&](const std::string& folder) {
            if (folder.empty()) return;
            folders.insert(folder);
            for (auto slash = folder.find('/'); slash != std::string::npos; slash = folder.find('/', slash + 1)) {
                folders.insert(folder.substr(0, slash));
            }
        };
        collect(im.folder);
        for (const auto& folder : im.extra_folders) {
            if (is_folder_allowed_for_viewer_locked(folder, bypass_locks, unlocked_folders)) {
                collect(folder);
            }
        }
        for (const auto& folder : folders) ++counts[folder];
    }
    std::unordered_map<std::string, const FolderLock*> lock_map;
    for (const auto& lock : folder_locks_) {
        const auto lkey = to_lower_ascii(lock.folder);
        lock_map[lkey] = &lock;
        // 如果某个更浅层的祖先目录锁尚未解锁，隐藏子目录锁名避免泄露目录层级结构。
        bool ancestor_locked = false;
        if (!bypass_locks) {
            for (const auto& other : folder_locks_) {
                const auto okey = to_lower_ascii(other.folder);
                if (lkey.size() > okey.size() && lkey.starts_with(okey) && lkey[okey.size()] == '/' &&
                    !unlocked_folders.contains(okey)) {
                    ancestor_locked = true;
                    break;
                }
            }
        }
        if (ancestor_locked) continue;
        const bool is_unlocked = bypass_locks || unlocked_folders.contains(lkey);
        if (!is_unlocked) counts.try_emplace(lock.folder, 0);
    }
    std::vector<std::pair<std::string, int>> vec(counts.begin(), counts.end());
    std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
        return to_lower_ascii(a.first) < to_lower_ascii(b.first);
    });
    json out = json::array();
    for (const auto& [name, count] : vec) {
        const auto lkey = to_lower_ascii(name);
        auto lit = lock_map.find(lkey);
        const bool locked = lit != lock_map.end();
        const bool unlocked = locked && (bypass_locks || unlocked_folders.contains(lkey));
        json entry = {{"name", name}, {"count", (locked && !unlocked) ? 0 : count}};
        if (is_series_folder_locked(name)) entry["isSeries"] = true;
        if (locked) {
            entry["locked"] = true;
            entry["unlocked"] = unlocked;
            if (!lit->second->hint.empty()) entry["hint"] = lit->second->hint;
        }
        out.push_back(std::move(entry));
    }
    return out;
}

std::optional<ImageItem> Store::find_image(const std::string& id) {
    std::shared_lock lk(mtx_);
    if (const auto* image = find_image_locked(id)) return *image;
    return std::nullopt;
}

ImageItem* Store::find_image_locked(const std::string& id) {
    const auto it = id_to_idx_.find(id);
    return it == id_to_idx_.end() ? nullptr : &images_[it->second];
}

const ImageItem* Store::find_image_locked(const std::string& id) const {
    const auto it = id_to_idx_.find(id);
    return it == id_to_idx_.end() ? nullptr : &images_[it->second];
}

std::pair<bool, std::string> Store::add_extra_tag(const std::string& raw_name) {
    const auto name = normalize_tag(raw_name);
    if (name.empty()) return {false, ""};
    const auto low = to_lower_ascii(name);
    std::unique_lock lk(mtx_);
    for (const auto& im : images_) {
        for (const auto& t : im.tags) {
            if (to_lower_ascii(t) == low) return {false, name};
        }
    }
    for (const auto& t : extra_tags_) {
        if (to_lower_ascii(t) == low) return {false, name};
    }
    extra_tags_.push_back(name);
    ++revision_;
    save_library_locked();
    return {true, name};
}

int Store::delete_tag(const std::string& raw_name) {
    const auto name = normalize_tag(raw_name);
    if (name.empty()) return 0;
    const auto low = to_lower_ascii(name);
    std::unique_lock lk(mtx_);
    int removed = 0;
    for (auto& im : images_) {
        const auto before = im.tags.size();
        std::erase_if(im.tags, [&](const std::string& t) { return to_lower_ascii(t) == low; });
        removed += static_cast<int>(before - im.tags.size());
    }
    const auto before_extra = extra_tags_.size();
    std::erase_if(extra_tags_, [&](const std::string& t) { return to_lower_ascii(t) == low; });
    removed += static_cast<int>(before_extra - extra_tags_.size());
    if (removed > 0) {
        ++revision_;
        save_library_locked();
    }
    return removed;
}

static std::string normalize_invite_input(const std::string& raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char c : raw) {
        if (c == '-' || std::isspace(c)) continue;
        out.push_back(static_cast<char>(std::toupper(c)));
    }
    return out;
}

json Store::ensure_invite_code() {
    std::unique_lock lk(mtx_);
    std::string today = today_local_date();
    if (invite_day_ != today || invite_code_.empty()) {
        // 8 位无易混字符，按本地日历日轮换。
        static constexpr char kInviteAlphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
        std::string seed = crypto::random_hex(16);
        std::string code;
        code.reserve(8);
        for (size_t i = 0; i < 8; ++i) {
            unsigned int byte_val = std::stoul(seed.substr(i * 2, 2), nullptr, 16);
            code.push_back(kInviteAlphabet[byte_val % (sizeof(kInviteAlphabet) - 1)]);
        }
        auto generated = now_utc_iso();
        write_json_atomic(paths_.data_dir / "invite-code.json", json{
            {"schemaVersion", 1},
            {"code", code},
            {"day", today},
            {"generatedUtc", generated},
        });
        invite_code_ = std::move(code);
        invite_day_ = std::move(today);
        invite_generated_utc_ = std::move(generated);
    }
    return {
        {"code", invite_code_},
        {"day", invite_day_},
        {"generatedUtc", invite_generated_utc_},
        {"note", "每天自动轮换一次，请在「用户中心 → 显示范围」填写邀请码"},
    };
}

bool Store::verify_invite_code(const std::string& code) {
    auto j = ensure_invite_code();
    std::string expected = normalize_invite_input(j["code"].get<std::string>());
    std::string actual = normalize_invite_input(code);
    return !expected.empty() && crypto::constant_time_eq(expected, actual);
}

} // namespace sakura::core
