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
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace sakura::core {

using json = nlohmann::json;

void write_file_atomic(const std::filesystem::path& p, std::string_view data, bool owner_only = false);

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
    std::string path;    // 相对 source_root，使用 '/' 分隔
    std::string folder;  // 相对目录路径或顶层目录
    std::vector<std::string> tags;
    int64_t size = 0;
    int width = 0;
    int height = 0;
    int orientation = 1;
    bool visible = true;
    std::string added_utc;
    std::string modified_utc;
    std::string observed_utc;
    std::string source_url, pixiv_id, danbooru_id, artist;
    std::vector<std::string> extra_folders;
    std::string autotag_checked_utc;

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
    std::string announcement = "欢迎来到桜色図書館喵 ~ ♪\n访客仅公开随机图库和排行\n登录后解锁下载与收藏等更多功能 ！\n想查看限制级内容 ？！点击「联系我们」加群领取邀请码解锁哦\n请慢慢享用本馆喵 ~\n问题反馈：请在管理面板配置联系方式";
    std::string contact = "WeChat: (未配置)\nQQ: (未配置)\nEmail: (未配置)";
    std::string background_id;
    int background_blur = 14;
    int background_dim = 28;
    int page_size = 35;
    bool allow_video = false;
    bool show_filenames = false;
    bool hero_enabled = true;
    std::string version = "v1.7.0";
    std::string tag_rules;
    std::string guide;
    std::string upload_rules;
    std::string site_access_mode = "off"; // "off" 或 "password"
    std::string site_access_password_hash;
    std::string site_access_salt;
    int site_access_iterations = 210000;
    std::string site_access_version;
    std::string site_access_hint;
    bool hide_from_search = true;
    bool encrypt_restricted_media = false;
    bool strip_restricted_metadata = true;
};

struct FolderLock {
    std::string folder;
    std::string password_hash;
    std::string salt;
    int iterations = 210000;
    std::string version;
    std::string hint;
};

struct AdminAccount {
    std::string username = "admin";
    std::string password_hash;
    std::string salt;
    int iterations = 210000;
    std::string password_changed_utc;
    std::string initial_password;
    std::string session_key;
    std::string user_session_key;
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

struct UsersSnapshot {
    uint64_t version = 0;
    std::vector<UserAccount> users;
    std::vector<uint8_t> data_key;
};

struct ReviewsSnapshot {
    uint64_t version = 0;
    std::vector<UploadSubmission> uploads;
    std::vector<TagSuggestion> suggestions;
    std::vector<DeletionSuggestion> deletions;
    std::vector<PermissionApplication> permissions;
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
    bool only_untagged = false;
    std::string visibility_filter; // "", "hidden", "public"
    std::string rating_scope;      // "", "all_ages", "R18", "AI", "Coser"
    bool no_source = false;
    std::string orientation;        // "", "landscape", "portrait", "square"
    std::string min_res;            // "", "2k", "4k"
    bool liked_only = false;
    std::string tag_mode = "and";   // "and" | "or"
    bool collapse_series = false;
    bool exclude_series = false;
    bool bypass_folder_locks = false;
    bool exclude_locked_folders = false;
    std::unordered_set<std::string> unlocked_folders;
};

struct TagVocabEntry {
    std::string key, zh, en, category;
    std::vector<std::string> aliases;
    std::vector<std::string> implies;
};

struct TagBatchItem {
    std::string image_id;
    std::vector<std::string> added, removed;
    std::optional<bool> visible_before;
    std::optional<bool> visible_after;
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
    std::string mode, artist;
    int64_t claimed_epoch = 0;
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

struct ImageSourceUpdate {
    ImageItem* image = nullptr;
    std::string source_url, pixiv_id, danbooru_id, artist;
};

struct TagWrite {
    std::vector<ImageTagUpdate> images;
    std::optional<std::vector<std::string>> extra_tags;
    std::optional<std::vector<TagBatchRecord>> batches;
    std::optional<std::vector<TagVocabEntry>> vocab;
    std::optional<std::vector<AutotagTask>> queue;
    bool bump_revision = false;
    std::vector<ImageSourceUpdate> sources;
    std::vector<std::pair<ImageItem*, std::string>> checked_images;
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
bool natural_less(const std::string& a, const std::string& b);
bool image_allowed_by_rating(const ImageItem& it,
                             bool unrestricted,
                             const std::unordered_set<std::string>& allowed);

class Store {
public:
    static constexpr size_t max_tag_batches = 200;
    static constexpr size_t max_autotag_tasks = 10000;

    explicit Store(Paths paths);
    ~Store();

    bool init();
    ScanResult reindex(bool force_full = false, const std::string& folder_filter = "");
    bool start_reindex_async(bool force_full = false, const std::string& folder_filter = "");
    bool start_phash_scan_async(int max_distance = 8);
    json phash_status() const;
    void prune_phash_groups_locked(const std::unordered_set<std::string>& removed_ids);
    size_t prune_orphan_likes_locked();

    const Paths& paths() const { return paths_; }

    // 线程安全读写锁访问
    std::shared_mutex& mutex() const { return mtx_; }

    // 只读快照/辅助
    SiteSettings settings_copy();
    AdminAccount admin_copy();
    std::string review_rules_hash_locked() const;
    static std::string default_tag_rules();
    static std::string default_upload_rules();
    std::string effective_tag_rules_locked() const;
    std::string effective_upload_rules_locked() const;

    // 缩略图与背景图按需生成（并发安全，支持优化 JPEG 与高压缩 WebP）
    std::string ensure_thumbnail(const std::string& id, int width, bool blur = false, bool webp = false, bool* timed_out = nullptr);
    std::string ensure_background(const std::string& bg_id, int width, bool webp = false, bool* timed_out = nullptr);
    std::filesystem::path pending_upload_path(const std::string& name) const;

    // 卡片 JSON 序列化（调用方持 shared/unique lock）
    json image_to_card_locked(const ImageItem& it, const UserAccount* user,
                              bool bypass_locks = true,
                              const std::unordered_set<std::string>& unlocked_folders = {}) const;
    bool image_is_untagged_locked(const ImageItem& im) const;
    int image_likes_locked(const std::string& image_id) const;
    bool user_liked_locked(const UserAccount* user, const std::string& image_id) const;

    // 查询引擎
    json query_images(const QueryParams& qp, const std::string& user_id);
    std::vector<std::string> matching_image_ids_locked(const QueryParams& qp) const;
    json list_tags(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed, const std::string& q_filter, bool include_extra = false, size_t max_items = 0, bool bypass_locks = false, const std::unordered_set<std::string>& unlocked_folders = {});
    json list_tags_locked(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed, const std::string& q_filter, bool include_extra = false, size_t max_items = 0, bool bypass_locks = false, const std::unordered_set<std::string>& unlocked_folders = {}) const;
    json list_tags_for_query(const QueryParams& qp, const std::string& user_id,
                             const std::string& q_filter, size_t max_items = 400) const;
    json list_folders(bool include_hidden, bool unrestricted, const std::unordered_set<std::string>& allowed, bool bypass_locks = false, const std::unordered_set<std::string>& unlocked_folders = {});
    bool is_series_folder_locked(const std::string& folder) const;
    bool is_site_locked() const;
    bool is_site_locked_locked() const;
    const FolderLock* find_folder_lock_locked(std::string_view folder) const;
    FolderLock* find_folder_lock_locked(std::string_view folder);
    const FolderLock* matching_folder_lock_locked(std::string_view folder) const;
    bool is_folder_locked_locked(std::string_view folder) const;
    bool is_folder_allowed_for_viewer_locked(std::string_view folder, bool bypass, const std::unordered_set<std::string>& unlocked_folders) const;
    bool image_allowed_by_folder_locks_locked(const ImageItem& im, bool bypass, const std::unordered_set<std::string>& unlocked_folders) const;
    std::optional<ImageItem> find_image(const std::string& id);
    std::pair<bool, std::string> add_extra_tag(const std::string& raw_name);
    int delete_tag(const std::string& raw_name);
    json tag_vocab_locked(bool admin) const;
    std::vector<std::string> folder_tags_for_locked(const std::string& folder) const;
    std::string canonicalize_tag_locked(const std::string& raw,
                                        const std::vector<TagVocabEntry>* vocab_override = nullptr) const;
    std::vector<std::string> expand_implies_locked(const std::vector<std::string>& tags,
                                                   const std::vector<TagVocabEntry>* vocab_override = nullptr) const;
    ImageTagUpdate build_tag_update_locked(ImageItem& image, const ImageTagEdit& edit,
                                           bool expand_implies = true,
                                           const std::vector<TagVocabEntry>* vocab_override = nullptr) const;
    const UserAccount* find_user_locked(std::string_view user_id) const;
    UserAccount* find_user_locked(std::string_view user_id);
    ImageItem* find_image_locked(const std::string& id);
    const ImageItem* find_image_locked(const std::string& id) const;
    bool tag_vocab_corrupt() const { return tag_vocab_corrupt_; }
    bool tag_batches_corrupt() const { return tag_batches_corrupt_; }
    bool autotag_queue_corrupt() const { return autotag_queue_corrupt_; }
    const std::vector<uint8_t>& data_key() const { return data_key_; }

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
    UsersSnapshot snapshot_users_locked(bool rebuild_likes = false);
    void flush_users_snapshot(const UsersSnapshot& snapshot);
    void save_reviews_locked();
    ReviewsSnapshot snapshot_reviews_locked();
    void flush_reviews_snapshot(const ReviewsSnapshot& snapshot);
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
    std::vector<std::string> no_tag_folders_{"待分类", "Pixiv", "新增上传"};
    std::vector<std::string> series_folders_;
    std::vector<FolderLock> folder_locks_;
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
    std::atomic<bool> phash_running_{false};
    std::atomic<int> phash_current_{0};
    std::atomic<int> phash_total_{0};

private:
    std::vector<const ImageItem*> matching_images_locked(const QueryParams& qp, const UserAccount* user = nullptr) const;
    ScanResult reindex_body(bool force_full, const std::string& folder_filter = "");
    void phash_scan_body(int max_distance);
    void load_all_locked();
    void rebuild_like_index_locked();
    void apply_image_aliases_locked();
    const std::string& canonical_image_id_locked(const std::string& id) const;
    std::string render_thumbnail(const std::filesystem::path& source, const std::filesystem::path& target, int width, bool blur = false, bool webp = false, bool* timed_out = nullptr);

    Paths paths_;
    mutable std::shared_mutex mtx_;
    bool admin_file_loaded_ = false;
    bool tag_vocab_corrupt_ = false;
    bool tag_batches_corrupt_ = false;
    bool autotag_queue_corrupt_ = false;
    std::atomic<bool> stop_requested_{false};
    std::mutex scan_thread_mtx_;
    std::thread scan_thread_;
    int phash_max_dist_ = 8;
    json phash_groups_ = json::array();
    std::string phash_last_error_;
    std::string phash_finished_utc_;
    std::mutex phash_thread_mtx_;
    std::thread phash_thread_;
    std::mutex thumb_mtx_;
    std::condition_variable thumb_done_;
    std::unordered_set<std::filesystem::path> thumb_running_;
    int thumb_gen_active_ = 0;
    std::unordered_map<std::string, int> like_counts_;
    bool canonical_ids_ = true;
    std::unordered_map<std::string, std::string> image_id_aliases_;
    std::unordered_map<std::string, std::string> source_path_aliases_;
    std::vector<uint8_t> data_key_;
    uint64_t users_version_ = 0;
    uint64_t reviews_version_ = 0;
    std::mutex users_io_mtx_;
    uint64_t users_flushed_version_ = 0;
    std::mutex reviews_io_mtx_;
    uint64_t reviews_flushed_version_ = 0;
};

} // namespace sakura::core
