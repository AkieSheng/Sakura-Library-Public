#include "paths.hpp"
#include "store.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"
#include "util.hpp"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <mutex>
#include <sstream>
#include <type_traits>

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

static void sort_tags(std::vector<std::string>& tags) {
    std::sort(tags.begin(), tags.end(), [](const auto& a, const auto& b) {
        return to_lower_ascii(a) < to_lower_ascii(b);
    });
}

ImageTagUpdate edit_image_tags(ImageItem& image, const ImageTagEdit& edit) {
    ImageTagUpdate update{&image, {}, edit.visible.value_or(image.visible), {image.id, {}, {}}};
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
        if (entry.category != "work" && entry.category != "character" && entry.category != "rating") {
            entry.category = "meta";
        }
        auto key = to_lower_ascii(entry.key);
        std::unordered_set<std::string> aliases{key};
        for (auto& alias : entry.aliases) alias = normalize_tag(alias);
        std::erase_if(entry.aliases, [&](const auto& alias) {
            return alias.empty() || !aliases.insert(to_lower_ascii(alias)).second;
        });
        auto [it, inserted] = index.emplace(std::move(key), vocab.size());
        if (inserted) vocab.push_back(std::move(entry));
        else vocab[it->second] = std::move(entry);
        ++saved;
    }
    return saved;
}

void rename_tag_vocab(std::vector<TagVocabEntry>& vocab, const std::string& from, const std::string& to) {
    const auto source = to_lower_ascii(from);
    const auto target = to_lower_ascii(to);
    if (source == target) return;
    TagVocabEntry old;
    std::erase_if(vocab, [&](const auto& entry) {
        if (to_lower_ascii(entry.key) != source) return false;
        old = entry;
        return true;
    });
    if (target.empty()) return;

    auto found = std::find_if(vocab.begin(), vocab.end(), [&](const auto& entry) {
        return to_lower_ascii(entry.key) == target;
    });
    TagVocabEntry next = found == vocab.end() ? old : *found;
    if (found != vocab.end()) {
        if (next.zh.empty()) next.zh = old.zh;
        if (next.en.empty()) next.en = old.en;
        next.aliases.insert(next.aliases.end(), old.aliases.begin(), old.aliases.end());
    }
    next.key = to;
    next.aliases.push_back(from);
    upsert_tag_vocab(vocab, {std::move(next)});
}

static json tag_vocab_display(const TagVocabEntry& entry) {
    return {{"key", entry.key}, {"zh", entry.zh}, {"en", entry.en}, {"category", entry.category}};
}

void to_json(json& j, const TagVocabEntry& entry) {
    j = tag_vocab_display(entry);
    j["aliases"] = entry.aliases;
}

void from_json(const json& j, TagVocabEntry& entry) {
    entry.key = j.at("key").get<std::string>();
    entry.zh = j.value("zh", "");
    entry.en = j.value("en", "");
    entry.category = j.value("category", "meta");
    entry.aliases = j.value("aliases", std::vector<std::string>{});
}

static void to_json(json& j, const TagBatchItem& item) {
    j = {{"imageId", item.image_id}, {"added", item.added}, {"removed", item.removed}};
}

static void from_json(const json& j, TagBatchItem& item) {
    j.at("imageId").get_to(item.image_id);
    j.at("added").get_to(item.added);
    j.at("removed").get_to(item.removed);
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
         {"updatedUtc", task.updated_utc}, {"appliedBatchId", task.applied_batch_id}};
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
    if (p) return p->get<std::string>();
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
    if (p) return p->get<bool>();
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
        throw std::runtime_error("Could not load " + utf8_path(p) + ": " + ex.what());
    }
}

template <typename T>
static void keep_last(std::vector<T>& items, size_t limit) {
    if (items.size() > limit) items.erase(items.begin(), items.end() - limit);
}

static void write_json_atomic(const fs::path& p, const json& j) {
    fs::create_directories(p.parent_path());
    fs::path tmp = p;
    tmp += "." + crypto::random_hex(8) + ".tmp";
    try {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        ofs.exceptions(std::ios::failbit | std::ios::badbit);
        ofs << j.dump(2);
        ofs.close();
        std::error_code ec;
        if (!sakura::util::replace_file_atomic(tmp, p, ec)) {
            throw fs::filesystem_error("replace", tmp, p, ec);
        }
    } catch (...) {
        sakura::util::remove_quiet(tmp);
        throw;
    }
}

Store::Store(Paths paths) : paths_(std::move(paths)) {}

Store::~Store() {
    std::lock_guard lk(scan_thread_mtx_);
    if (scan_thread_.joinable()) scan_thread_.join();
}

bool Store::init() {
    std::unique_lock lk(mtx_);
    fs::create_directories(paths_.data_dir);
    fs::create_directories(paths_.thumbs_dir);
    fs::create_directories(paths_.trash_dir);
    fs::create_directories(paths_.bg_dir);
    fs::create_directories(paths_.review_uploads_dir);

    load_all_locked();

    // 若 admin.json 不存在或未初始化密码，自动生成初始口令并落盘
    if (admin_.password_hash.empty() || admin_.session_key.empty()) {
        const bool generated_password = admin_.password_hash.empty();
        if (admin_.session_key.empty()) admin_.session_key = crypto::random_hex(32);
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
                      << "' in " << utf8_path(paths_.data_dir / "admin.json") << "\n";
        }
    }
    return true;
}

void Store::load_all_locked() {
    json j;
    // 1. admin.json
    if (read_json_file(paths_.data_dir / "admin.json", j)) {
        admin_.username = jstr(j, "username", "Username", "admin");
        admin_.password_hash = jstr(j, "passwordHash", "PasswordHash");
        admin_.salt = jstr(j, "salt", "Salt");
        admin_.iterations = jint(j, "iterations", "Iterations", crypto::kDefaultPbkdf2Iterations);
        admin_.password_changed_utc = jstr(j, "passwordChangedUtc", "PasswordChangedUtc");
        admin_.initial_password = jstr(j, "initialPassword", "InitialPassword");
        admin_.session_key = jstr(j, "sessionKey", "SessionKey");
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
            im.tags = jstrvec(item, "tags", "Tags");
            im.size = ji64(item, "size", "Size");
            im.width = jint(item, "width", "Width");
            im.height = jint(item, "height", "Height");
            im.orientation = jint(item, "orientation", "Orientation", 1);
            im.visible = jbool(item, "visible", "Visible", true);
            im.added_utc = jstr(item, "addedUtc", "AddedUtc");
            im.modified_utc = jstr(item, "modifiedUtc", "ModifiedUtc");
            im.observed_utc = jstr(item, "observedUtc", "ObservedUtc");
            if (im.id.empty() || im.path.empty()) throw std::runtime_error("Invalid image in library.json");
            images_.push_back(std::move(im));
        }
        rebuild_index_map_locked();
    }

    // 4. users.json
    if (read_json_file(paths_.data_dir / "users.json", j)) {
        users_.clear();
        const json* arr = jarray(j, "users", "Users");
        const json* likes = jget(j, "likes", "Likes");
        if (!arr) throw std::runtime_error("users.json has no users list");
        if (likes && !likes->is_object()) throw std::runtime_error("Invalid likes in users.json");
        for (const auto& u : *arr) {
            UserAccount ua;
            ua.id = jstr(u, "id", "Id");
            ua.username = jstr(u, "username", "Username");
            ua.email = jstr(u, "email", "Email");
            ua.email_normalized = jstr(u, "emailNormalized", "EmailNormalized");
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
    if (read_json_file(paths_.data_dir / "folders.json", j) ||
        read_json_file(paths_.data_dir / "index-options.json", j)) {
        exclude_folders_ = jstrvec(j, "exclude", "Exclude");
        max_depth_ = jint(j, "maxDepth", "MaxDepth", 6);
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

static json library_document(const std::vector<ImageItem>& images, const std::vector<std::string>& extra_tags,
                             int64_t revision, const std::string& last_index_utc) {
    json arr = json::array();
    for (const auto& im : images) {
        arr.push_back({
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
        });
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
    for (auto& item : write.images) {
        item.image->tags = std::move(item.tags);
        item.image->visible = item.visible;
    }
    if (write.extra_tags) extra_tags_ = std::move(*write.extra_tags);
    if (write.bump_revision || !write.images.empty() || write.extra_tags) {
        ++revision_;
        save_library_locked();
    }
    if (write.batches) {
        tag_batches_ = std::move(*write.batches);
        save_tag_batches_locked();
    }
    if (write.vocab) {
        tag_vocab_ = std::move(*write.vocab);
        save_tag_vocab_locked();
    }
    if (write.queue) {
        autotag_queue_ = std::move(*write.queue);
        save_autotag_queue_locked();
    }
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
    };
}

void Store::save_settings_locked() {
    write_json_atomic(paths_.data_dir / "settings.json", settings_json_locked());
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
        {"ratingTags", admin_.has_rating_tags ? json(admin_.rating_tags) : json(nullptr)},
    };
    write_json_atomic(paths_.data_dir / "admin.json", j);
}

void Store::save_users_locked(bool rebuild_likes) {
    json arr = json::array();
    json likes = json::object();
    for (const auto& u : users_) {
        arr.push_back({
            {"id", u.id},
            {"username", u.username},
            {"email", nullable_string(u.email)},
            {"emailNormalized", nullable_string(u.email_normalized)},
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
    if (rebuild_likes) rebuild_like_index_locked();
    write_json_atomic(paths_.data_dir / "users.json", json{{"schemaVersion", 4}, {"users", arr}, {"likes", likes}});
}

void Store::save_reviews_locked() {
    json up = json::array();
    for (const auto& s : uploads_) {
        up.push_back({
            {"id", s.id}, {"fileName", s.file_name}, {"storedName", s.temp_file},
            {"size", s.size}, {"width", s.width}, {"height", s.height}, {"tags", s.tags},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"targetFolder", s.target_folder}, {"imageId", s.image_id},
            {"rejectReason", s.reject_reason}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
        });
    }
    json sg = json::array();
    for (const auto& s : suggestions_) {
        sg.push_back({
            {"id", s.id}, {"imageId", s.image_id}, {"tags", s.tags}, {"note", s.note},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
            {"rejectReason", s.reject_reason},
        });
    }
    json dl = json::array();
    for (const auto& s : deletions_) {
        dl.push_back({
            {"id", s.id}, {"imageId", s.image_id}, {"reason", s.reason},
            {"username", s.username}, {"userId", s.user_id}, {"createdUtc", s.created_utc},
            {"status", s.status}, {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)},
            {"rejectReason", s.reject_reason},
        });
    }
    json pm = json::array();
    for (const auto& s : permissions_) {
        pm.push_back({
            {"id", s.id}, {"userId", s.user_id}, {"username", s.username}, {"kinds", s.kinds},
            {"reason", s.reason}, {"createdUtc", s.created_utc}, {"status", s.status},
            {"reviewedBy", s.reviewed_by}, {"reviewedUtc", nullable_string(s.reviewed_utc)}, {"rejectReason", s.reject_reason},
        });
    }
    write_json_atomic(paths_.data_dir / "review.json", json{{"schemaVersion", 2},
                      {"uploads", up}, {"suggestions", sg}, {"deletions", dl}, {"permissionRequests", pm}});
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
    write_json_atomic(paths_.data_dir / "folders.json",
                      json{{"exclude", exclude_folders_}, {"maxDepth", max_depth_}});
}

void Store::append_move_log_locked(const json& entry) {
    append_move_logs_locked({entry});
}

void Store::append_move_logs_locked(const std::vector<json>& entries) {
    fs::path p = paths_.data_dir / "move-log.json";
    json arr = json::array();
    json existing;
    if (read_json_file(p, existing, true)) {
        if (!existing.is_array()) throw std::runtime_error("Invalid move-log.json");
        arr = std::move(existing);
    }
    for (const auto& entry : entries) arr.push_back(entry);
    if (arr.size() > 2000) arr.erase(arr.begin(), arr.end() - 2000);
    write_json_atomic(p, arr);
}

SiteSettings Store::settings_copy() {
    std::shared_lock lk(mtx_);
    return settings_;
}

AdminAccount Store::admin_copy() {
    std::shared_lock lk(mtx_);
    return admin_;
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

static std::string normalize_folder_tag(const std::string& name) {
    std::istringstream parts(name);
    std::string tag, word;
    while (parts >> word) {
        if (!tag.empty()) tag += ' ';
        tag += word;
    }

    // C# 的标签长度按 UTF-16 码元计算。
    size_t pos = 0;
    int units = 0;
    while (pos < tag.size()) {
        const auto first = static_cast<unsigned char>(tag[pos]);
        const auto bytes = first < 0x80 ? 1 : first < 0xe0 ? 2 : first < 0xf0 ? 3 : 4;
        units += bytes == 4 ? 2 : 1;
        if (units > 40) break;
        pos += bytes;
    }
    return tag.substr(0, pos);
}

ScanResult Store::reindex(bool force_full) {
    if (scan_running_.exchange(true)) {
        std::shared_lock lk(mtx_);
        return last_scan_;
    }
    return reindex_body(force_full);
}

bool Store::start_reindex_async(bool force_full) {
    std::lock_guard lk(scan_thread_mtx_);
    if (scan_running_.exchange(true)) return false;
    if (scan_thread_.joinable()) scan_thread_.join();
    scan_thread_ = std::thread([this, force_full]() {
        try {
            reindex_body(force_full);
        } catch (const std::exception& ex) {
            std::unique_lock lock(mtx_);
            scan_log_.push_back("[" + now_utc_iso() + "] failed: " + ex.what());
            if (scan_log_.size() > 50) scan_log_.erase(scan_log_.begin());
        }
    });
    return true;
}

ScanResult Store::reindex_body(bool force_full) {
    const struct ResetScan {
        std::atomic<bool>& running;
        ~ResetScan() { running.store(false); }
    } reset{scan_running_};
    scan_current_.store(0);
    scan_total_.store(0);

    const auto started = std::chrono::steady_clock::now();
    ScanResult res;
    std::vector<std::string> excludes, extra_tags;
    std::vector<ImageItem> previous;
    bool canonical;
    std::unordered_map<std::string, std::string> aliases, source_aliases;
    int64_t revision;
    int depth;
    {
        std::shared_lock lk(mtx_);
        excludes = exclude_folders_;
        depth = max_depth_;
        previous = images_;
        extra_tags = extra_tags_;
        revision = revision_;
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
    for (const auto& folder : excludes) excluded.insert(to_lower_ascii(normalize_folder_tag(folder)));

    const auto effective_depth = depth > 0 ? depth : 6;
    const auto root_modified = fs::last_write_time(paths_.source_root);
    std::vector<std::pair<std::string, std::string>> files;
    for (auto it = fs::recursive_directory_iterator(paths_.source_root);
         it != fs::recursive_directory_iterator(); ++it) {
        const auto name = to_lower_ascii(utf8_path(it->path().filename()));
        const auto type = it->symlink_status();
        if (fs::is_symlink(type)) {
            it.disable_recursion_pending();
            continue;
        }
        if (fs::is_directory(type)) {
            if (it.depth() >= effective_depth || name.starts_with('.') || name.starts_with('$') ||
                name == "node_modules" || excluded.contains(name)) {
                it.disable_recursion_pending();
                ++res.skipped_folders;
            }
            continue;
        }
        if (!fs::is_regular_file(type) || name.starts_with('.')) continue;
        auto relative = utf8_path(it->path().lexically_relative(paths_.source_root));
        if (!img::is_supported_image_ext(relative)) continue;
        files.emplace_back(to_lower_ascii(relative), std::move(relative));
    }
    if (files.empty() && !previous.empty() && !force_full)
        throw std::runtime_error("Empty gallery scan refused. Check the mount before forcing a full scan.");
    std::sort(files.begin(), files.end());
    scan_total_.store(static_cast<int>(files.size()));

    const auto observed = now_utc_iso();
    std::vector<ImageItem> next_images;
    next_images.reserve(files.size());
    std::unordered_map<std::string, size_t> next_index;
    next_index.reserve(files.size());
    std::unordered_set<std::string> active_tags;
    int scanned_count = 0;
    for (const auto& [_, relative] : files) {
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
        if (next_index.contains(id)) {
            ++res.duplicates;
            continue;
        }

        const auto same_content = old_by_id.find(id);
        const bool added = same_content == old_by_id.end();
        ImageItem im;
        if (!added) im = *same_content->second;
        else if (old) im = *old;
        else im.added_utc = observed;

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

        if (added || slash != relative.find('/')) {
            std::istringstream segments(im.folder);
            std::string segment;
            std::unordered_set<std::string> tags;
            for (const auto& tag : im.tags) tags.insert(to_lower_ascii(tag));
            while (std::getline(segments, segment, '/')) {
                auto tag = normalize_folder_tag(segment);
                if (!tag.empty() && tags.insert(to_lower_ascii(tag)).second) im.tags.push_back(std::move(tag));
            }
            std::sort(im.tags.begin(), im.tags.end(), [](const auto& a, const auto& b) {
                return to_lower_ascii(a) < to_lower_ascii(b);
            });
        }
        for (const auto& tag : im.tags) active_tags.insert(to_lower_ascii(tag));
        next_index.emplace(im.id, next_images.size());
        next_images.push_back(std::move(im));
        if (added) ++res.added;
    }

    std::erase_if(extra_tags, [&](const auto& tag) { return !active_tags.insert(to_lower_ascii(tag)).second; });
    for (const auto& im : previous) {
        if (!next_index.contains(im.id) && !aliases.contains(im.id)) ++res.removed;
    }
    res.total = static_cast<int>(next_images.size());
    res.seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    res.finished_utc = now_utc_iso();

    std::unique_lock lk(mtx_);
    if (revision_ != revision || exclude_folders_ != excludes || max_depth_ != depth ||
        fs::last_write_time(paths_.source_root) != root_modified) {
        throw std::runtime_error("Gallery changed during scan");
    }
    const auto doc = build_library_doc(next_images, extra_tags, revision + 1, res.finished_utc, true,
                                       aliases, source_aliases);
    write_json_atomic(paths_.data_dir / "library.json", doc);
    canonical_ids_ = true;
    image_id_aliases_ = std::move(aliases);
    source_path_aliases_ = std::move(source_aliases);
    images_ = std::move(next_images);
    id_to_idx_ = std::move(next_index);
    if (!canonical) {
        apply_image_aliases_locked();
        rebuild_like_index_locked();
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

std::string Store::render_thumbnail(const fs::path& source, const fs::path& target, int width, bool blur, bool webp) {
    // 热命中直接返回，不进生成闸门（亚毫秒级）
    if (has_file_bytes(target)) return utf8_path(target);
    {
        // 限制同时冷解码/编码张数（最多 2 张并发），防止 1 核小内存机器 45 图并发冷解码互相抢占 CPU 与内存
        std::unique_lock lk(thumb_mtx_);
        thumb_done_.wait(lk, [&] { return !thumb_running_.contains(target) && thumb_gen_active_ < 2; });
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

std::string Store::ensure_thumbnail(const std::string& id, int width, bool blur, bool webp) {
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
    return render_thumbnail(paths_.source_root / path_from_utf8(rel), dst, w, blur, webp);
}

std::string Store::ensure_background(const std::string& bg_id, int width, bool webp) {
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
    return render_thumbnail(src, dst, w, false, webp);
}

fs::path Store::pending_upload_path(const std::string& name) const {
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\\:") != std::string::npos) return {};
    const auto file = path_from_utf8(name);
    const auto preferred = paths_.review_uploads_dir / file;
    if (fs::exists(preferred)) return preferred;
    return paths_.data_dir / "review-uploads" / file;
}

bool Store::image_allowed_by_rating_locked(const ImageItem& it,
                                           bool unrestricted,
                                           const std::unordered_set<std::string>& allowed) const {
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
        if (allow_r18) return false;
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

json Store::image_to_card_locked(const ImageItem& it, const UserAccount* user) const {
    return {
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
}

static bool matches_folder(const std::string& img_folder, const std::string& filter_folder) {
    if (filter_folder.empty()) return true;
    if (img_folder == filter_folder) return true;
    return img_folder.size() > filter_folder.size() &&
           img_folder.compare(0, filter_folder.size(), filter_folder) == 0 &&
           img_folder[filter_folder.size()] == '/';
}

using TagVocabIndex = std::unordered_multimap<std::string, const TagVocabEntry*>;

static bool matches_query_with_vocab(const ImageItem& it, const QueryParams& qp,
                                     const TagVocabIndex& vocab) {
    if (!qp.include_hidden && !it.visible) return false;
    if (!matches_folder(it.folder, qp.folder)) return false;

    auto has_tag = [&](const std::string& needle) {
        std::string nl = to_lower_ascii(needle);
        for (const auto& t : it.tags) {
            if (to_lower_ascii(t) == nl) return true;
        }
        return false;
    };
    for (const auto& inc : qp.include_tags) {
        if (!inc.empty() && !has_tag(inc)) return false;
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

json Store::query_images(const QueryParams& qp, const std::string& user_id) {
    std::shared_lock lk(mtx_);
    const UserAccount* user = nullptr;
    if (!user_id.empty()) {
        for (const auto& u : users_) {
            if (u.id == user_id) { user = &u; break; }
        }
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
        if (!image_allowed_by_rating_locked(im, qp.unrestricted_rating, qp.allowed_ratings)) continue;
        if (!matches_query_with_vocab(im, qp, vocab)) continue;
        matched.push_back(&im);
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
        items.push_back(image_to_card_locked(*matched[i], user));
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
                      const std::string& q_filter, bool include_extra, size_t max_items) {
    std::shared_lock lk(mtx_);
    return list_tags_locked(include_hidden, unrestricted, allowed, q_filter, include_extra, max_items);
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
        json entry = tag.vocab ? *tag.vocab : TagVocabEntry{tag.name, {}, {}, {}, {}};
        entry["count"] = tag.count;
        entry["inVocab"] = tag.vocab != nullptr;
        entries.push_back(std::move(entry));
    }
    return {{"entries", std::move(entries)}};
}

json Store::list_tags_locked(bool include_hidden, bool unrestricted,
                             const std::unordered_set<std::string>& allowed,
                             const std::string& q_filter, bool include_extra, size_t max_items) const {
    std::unordered_map<std::string, std::pair<std::string, int>> counts;
    for (const auto& im : images_) {
        if (!include_hidden && !im.visible) continue;
        if (!image_allowed_by_rating_locked(im, unrestricted, allowed)) continue;
        for (const auto& t : im.tags) {
            auto key = to_lower_ascii(t);
            auto it = counts.find(key);
            if (it == counts.end()) counts.emplace(std::move(key), std::make_pair(t, 1));
            else ++it->second.second;
        }
    }
    if (include_extra) {
        for (const auto& t : extra_tags_) {
            auto key = to_lower_ascii(t);
            if (!counts.contains(key)) counts.emplace(std::move(key), std::make_pair(t, 0));
        }
    }
    std::string ql = to_lower_ascii(q_filter);
    std::vector<std::pair<std::string, int>> vec;
    vec.reserve(counts.size());
    for (const auto& [_, entry] : counts) vec.push_back(entry);
    std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
        return to_lower_ascii(a.first) < to_lower_ascii(b.first);
    });
    std::unordered_map<std::string, const TagVocabEntry*> vocab_by_key;
    for (const auto& entry : tag_vocab_) vocab_by_key.emplace(to_lower_ascii(entry.key), &entry);

    json out = json::array();
    for (const auto& [name, count] : vec) {
        const auto key = to_lower_ascii(name);
        if (!ql.empty() && key.find(ql) == std::string::npos) continue;
        json entry = {{"name", name}, {"count", count}};
        if (auto it = vocab_by_key.find(key); it != vocab_by_key.end()) {
            entry["zh"] = it->second->zh;
            entry["en"] = it->second->en;
            entry["category"] = it->second->category;
        }
        out.push_back(std::move(entry));
        if (max_items > 0 && out.size() >= max_items) break;
    }
    return out;
}

json Store::list_folders(bool include_hidden, bool unrestricted,
                         const std::unordered_set<std::string>& allowed) {
    std::shared_lock lk(mtx_);
    std::unordered_map<std::string, int> counts;
    for (const auto& im : images_) {
        if (!include_hidden && !im.visible) continue;
        if (!image_allowed_by_rating_locked(im, unrestricted, allowed)) continue;
        if (im.folder.empty()) continue;
        ++counts[im.folder];
        for (auto slash = im.folder.find('/'); slash != std::string::npos; slash = im.folder.find('/', slash + 1)) {
            ++counts[im.folder.substr(0, slash)];
        }
    }
    std::vector<std::pair<std::string, int>> vec(counts.begin(), counts.end());
    std::sort(vec.begin(), vec.end(), [](const auto& a, const auto& b) {
        return to_lower_ascii(a.first) < to_lower_ascii(b.first);
    });
    json out = json::array();
    for (const auto& [name, count] : vec) {
        out.push_back({{"name", name}, {"count", count}});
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
    const auto name = normalize_folder_tag(raw_name);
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
    const auto name = normalize_folder_tag(raw_name);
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
        // 与主分支 InviteCode.cs 保持一致：8 位无易混字符，按本地日历日轮换。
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
