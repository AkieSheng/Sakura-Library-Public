#pragma once

#include <nlohmann/json.hpp>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <numeric>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace sakura::core {

using json = nlohmann::json;

struct Paths {
    std::filesystem::path root;
    std::filesystem::path source_root;
    std::filesystem::path data_dir;
    std::filesystem::path thumbs_dir;
    std::filesystem::path web_root;
    std::filesystem::path trash_dir;
    std::filesystem::path bg_dir;
    std::filesystem::path review_uploads_dir;
};

struct ImageItem {
    std::string id;
    std::string path;   // relative to source_root, '/' separated
    std::string folder; // relative folder path or top folder
    std::vector<std::string> tags;
    int64_t size = 0;
    int width = 0;
    int height = 0;
    int orientation = 1;
    bool visible = true;
    std::string added_utc;
    std::string modified_utc;
    std::string observed_utc;

    std::string file_name() const {
        auto pos = path.rfind('/');
        return pos == std::string::npos ? path : path.substr(pos + 1);
    }
    std::string aspect() const {
        if (width <= 0 || height <= 0) return "1 / 1";
        const int divisor = std::gcd(width, height);
        return std::to_string(width / divisor) + " / " + std::to_string(height / divisor);
    }
};

struct SiteSettings {
    std::string site_name = "桜色図書館";
    std::string site_name_en = "Sakura Library";
    std::string tagline = "随机邂逅一张画 ✿";
    std::string announcement = "欢迎来到桜色図書館喵 ~ ♪\n访客仅公开随机图库和排行\n登录后解锁下载与收藏等更多功能 ！\n想查看限制级内容 ？！点击「联系我们」加群领取邀请码解锁哦\n请慢慢享用本馆喵 ~\n问题反馈：3318135348@qq.com / shengakie@gmail.com";
    std::string contact = "Wechat: Violetdesu\nQQ: 3318135348\nEmail: shengakie@gmail.com";
    std::string background_id;
    int background_blur = 14;
    int background_dim = 28;
    int page_size = 35;
    bool allow_video = false;
    bool show_filenames = false;
    bool hero_enabled = true;
    std::string version = "v1.4";
    std::string tag_rules;
    std::string guide;
    std::string upload_rules;
};

struct AdminAccount {
    std::string username = "admin";
    std::string password_hash;
    std::string salt;
    int iterations = 210000;
    std::string password_changed_utc;
    std::string initial_password;
    std::string session_key;
    bool has_rating_tags = false;
    std::vector<std::string> rating_tags;
};

struct UserAccount {
    std::string id;
    std::string username;
    std::string email;
    std::string email_normalized;
    bool email_verified = false;
    std::string bio;
    std::string password_hash;
    std::string salt;
    int iterations = 210000;
    std::string created_utc;
    std::string last_login_utc;
    bool banned = false;
    std::string ban_reason;
    std::string banned_utc;
    bool rating_unlocked = false;
    std::string rating_unlocked_utc;
    std::string rating_unlocked_day;
    bool has_rating_scope = false;
    std::vector<std::string> rating_tags;
    std::string password_reset_utc;
    std::vector<std::string> review_permissions; // "upload", "tag"
    std::string rules_ack_hash;
    std::string rules_ack_utc;
    std::vector<std::string> liked_ids;
};

struct BackgroundItem {
    std::string id;
    std::string file_name;
    std::string source_path;
    std::string label;
    std::string added_utc;
    int64_t bytes = 0;
};

struct UploadSubmission {
    std::string id;
    std::string file_name;
    std::string temp_file;
    int64_t size = 0;
    int width = 0;
    int height = 0;
    std::vector<std::string> tags;
    std::string username;
    std::string user_id;
    std::string created_utc;
    std::string status = "pending"; // pending / approved / rejected
    std::string target_folder;
    std::string image_id;
    std::string reject_reason;
    std::string reviewed_by;
    std::string reviewed_utc;
};

struct TagSuggestion {
    std::string id;
    std::string image_id;
    std::vector<std::string> tags;
    std::string note;
    std::string username;
    std::string user_id;
    std::string created_utc;
    std::string status = "pending";
    std::string reviewed_by;
    std::string reviewed_utc;
    std::string reject_reason;
};

struct DeletionSuggestion {
    std::string id;
    std::string image_id;
    std::string reason;
    std::string username;
    std::string user_id;
    std::string created_utc;
    std::string status = "pending";
    std::string reviewed_by;
    std::string reviewed_utc;
    std::string reject_reason;
};

struct PermissionApplication {
    std::string id;
    std::string user_id;
    std::string username;
    std::vector<std::string> kinds;
    std::string reason;
    std::string created_utc;
    std::string status = "pending";
    std::string reviewed_by;
    std::string reviewed_utc;
    std::string reject_reason;
};

struct ScanResult {
    int total = 0;
    int added = 0;
    int removed = 0;
    int duplicates = 0;
    int skipped_folders = 0;
    double seconds = 0.0;
    std::string finished_utc;
};

struct QueryParams {
    std::string q;
    std::vector<std::string> include_tags;
    std::vector<std::string> exclude_tags;
    std::string folder;
    std::string sort = "random";
    uint64_t seed = 1;
    int page = 1;
    int page_size = 35;
    int max_page_size = 200;
    bool include_hidden = false;
    bool unrestricted_rating = false;
    std::unordered_set<std::string> allowed_ratings;
};

struct TagVocabEntry {
    std::string key, zh, en, category;
    std::vector<std::string> aliases;
};

struct TagBatchItem {
    std::string image_id;
    std::vector<std::string> added, removed;
};

struct TagBatchRecord {
    std::string batch_id, created_utc, source, note;
    bool rolled_back = false;
    std::string rolled_back_utc;
    std::vector<TagBatchItem> items;
};

struct AutotagTask {
    std::string id, image_id, status, engine;
    double similarity = 0.0;
    std::string source_url, pixiv_id, danbooru_id;
    std::vector<std::string> suggested_tags;
    json suggested_vocab = json::array();
    std::string rating_suggestion;
    std::vector<std::string> raw_tags;
    std::string note, error, created_utc, updated_utc, applied_batch_id;
};

struct ImageTagEdit {
    std::vector<std::string> add, remove;
    std::optional<bool> visible;
};

struct ImageTagUpdate {
    ImageItem* image;
    std::vector<std::string> tags;
    bool visible;
    TagBatchItem delta;

    bool changed() const { return tags != image->tags || visible != image->visible; }
};

struct TagWrite {
    std::vector<ImageTagUpdate> images;
    std::optional<std::vector<std::string>> extra_tags;
    std::optional<std::vector<TagBatchRecord>> batches;
    std::optional<std::vector<TagVocabEntry>> vocab;
    std::optional<std::vector<AutotagTask>> queue;
    bool bump_revision = false;
};

void to_json(json& j, const TagVocabEntry& entry);
void from_json(const json& j, TagVocabEntry& entry);
void to_json(json& j, const TagBatchRecord& batch);
void to_json(json& j, const AutotagTask& task);
void from_json(const json& j, AutotagTask& task);
ImageTagUpdate edit_image_tags(ImageItem& image, const ImageTagEdit& edit);
bool replace_tag(std::vector<std::string>& tags, const std::string& from, const std::string& to);
size_t upsert_tag_vocab(std::vector<TagVocabEntry>& vocab, std::vector<TagVocabEntry> entries);
void rename_tag_vocab(std::vector<TagVocabEntry>& vocab, const std::string& from, const std::string& to);

std::string now_utc_iso();
std::string today_local_date();
std::string to_lower_ascii(std::string s);
std::vector<std::string> split_tags(const std::string& raw);
std::string normalize_tag(const std::string& raw);
std::vector<std::string> folder_tags(const std::string& folder);
bool is_display_category_tag(const std::string& tag);
bool is_gated_rating(const std::string& tag);
std::string canonical_rating_choice(const std::string& tag);
std::vector<std::string> normalize_rating_selection(const std::vector<std::string>& raw,
                                                    bool legacy_implicit_all_ages,
                                                    bool allow_gated);
bool matches_query(const ImageItem& item, const QueryParams& params);

class Store {
public:
    static constexpr size_t max_tag_batches = 200;
    static constexpr size_t max_autotag_tasks = 2000;

    explicit Store(Paths paths);
    ~Store();

    bool init();
    ScanResult reindex(bool force_full = false);
    bool start_reindex_async(bool force_full = false);

    const Paths& paths() const { return paths_; }

    // 线程安全读写锁访问
    std::shared_mutex& mutex() const { return mtx_; }

    // 只读快照/辅助
    SiteSettings settings_copy();
    AdminAccount admin_copy();
    std::string review_rules_hash_locked() const;
    std::string effective_tag_rules_locked() const;
    std::string effective_upload_rules_locked() const;

    // 缩略图与背景图按需生成（并发安全，支持优化 JPEG 与高压缩 WebP）
    std::string ensure_thumbnail(const std::string& id, int width, bool blur = false, bool webp = false);
    std::string ensure_background(const std::string& bg_id, int width, bool webp = false);
    std::filesystem::path pending_upload_path(const std::string& name) const;

    // 卡片 JSON 序列化（调用方持 shared/unique lock）
    json image_to_card_locked(const ImageItem& it, const UserAccount* user) const;
    bool image_allowed_by_rating_locked(const ImageItem& it,
                                        bool unrestricted,
                                        const std::unordered_set<std::string>& allowed) const;
    int image_likes_locked(const std::string& image_id) const;
    bool user_liked_locked(const UserAccount* user, const std::string& image_id) const;

    // 查询引擎
    json query_images(const QueryParams& qp, const std::string& user_id);
    json list_tags(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed, const std::string& q_filter, bool include_extra = false, size_t max_items = 0);
    json list_tags_locked(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed, const std::string& q_filter, bool include_extra = false, size_t max_items = 0) const;
    json list_folders(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed);
    std::optional<ImageItem> find_image(const std::string& id);
    std::pair<bool, std::string> add_extra_tag(const std::string& raw_name);
    int delete_tag(const std::string& raw_name);
    json tag_vocab_locked(bool admin) const;
    ImageItem* find_image_locked(const std::string& id);
    const ImageItem* find_image_locked(const std::string& id) const;
    bool tag_vocab_corrupt() const { return tag_vocab_corrupt_; }
    bool tag_batches_corrupt() const { return tag_batches_corrupt_; }
    bool autotag_queue_corrupt() const { return autotag_queue_corrupt_; }

    // 邀请码（每日自动轮换）
    json ensure_invite_code();
    bool verify_invite_code(const std::string& code);

    // 持久化（调用方需持 unique_lock）
    json scan_result_locked() const;
    void save_library_locked();
    void save_tag_vocab_locked();
    void save_tag_batches_locked();
    void save_autotag_queue_locked();
    void commit_tag_write_locked(TagWrite write);
    void rebuild_index_map_locked();
    json settings_json_locked() const;
    void save_settings_locked();
    void save_admin_locked();
    void save_users_locked(bool rebuild_likes = false);
    void save_reviews_locked();
    void save_backgrounds_locked();
    void save_index_options_locked();
    void append_move_log_locked(const json& entry);
    void append_move_logs_locked(const std::vector<json>& entries);

    // 内部状态（受 mtx_ 保护）
    std::vector<ImageItem> images_;
    std::unordered_map<std::string, size_t> id_to_idx_;
    std::vector<std::string> extra_tags_;
    std::vector<TagVocabEntry> tag_vocab_;
    std::vector<TagBatchRecord> tag_batches_;
    std::vector<AutotagTask> autotag_queue_;
    int64_t revision_ = 1;
    std::string last_index_utc_;
    std::string worker_last_seen_utc_;
    int64_t worker_last_seen_epoch_ = 0;

    SiteSettings settings_;
    AdminAccount admin_;
    std::vector<UserAccount> users_;
    std::vector<BackgroundItem> backgrounds_;
    std::vector<std::string> exclude_folders_;
    int max_depth_ = 6;

    std::vector<UploadSubmission> uploads_;
    std::vector<TagSuggestion> suggestions_;
    std::vector<DeletionSuggestion> deletions_;
    std::vector<PermissionApplication> permissions_;

    std::string invite_code_;
    std::string invite_day_;
    std::string invite_generated_utc_;

    std::atomic<bool> scan_running_{false};
    std::atomic<int> scan_current_{0};
    std::atomic<int> scan_total_{0};
    ScanResult last_scan_;
    std::vector<std::string> scan_log_;

private:
    ScanResult reindex_body(bool force_full);
    void load_all_locked();
    void rebuild_like_index_locked();
    void apply_image_aliases_locked();
    const std::string& canonical_image_id_locked(const std::string& id) const;
    std::string render_thumbnail(const std::filesystem::path& source, const std::filesystem::path& target, int width, bool blur = false, bool webp = false);

    Paths paths_;
    mutable std::shared_mutex mtx_;
    bool tag_vocab_corrupt_ = false;
    bool tag_batches_corrupt_ = false;
    bool autotag_queue_corrupt_ = false;
    std::mutex scan_thread_mtx_;
    std::thread scan_thread_;
    std::mutex thumb_mtx_;
    std::condition_variable thumb_done_;
    std::unordered_set<std::filesystem::path> thumb_running_;
    int thumb_gen_active_ = 0;
    std::unordered_map<std::string, int> like_counts_;
    bool canonical_ids_ = true;
    std::unordered_map<std::string, std::string> image_id_aliases_;
    std::unordered_map<std::string, std::string> source_path_aliases_;
};

} // namespace sakura::core
