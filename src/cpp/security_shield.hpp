#pragma once

#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace sakura::sec {

// 客户端 IP 网络属性判定结果（区分原生住宅、机房/机场 IDC、广播 IP）
struct IpRiskInfo {
    std::string category = "residential"; // residential / datacenter / broadcast
    std::string label = "常规网络";
    uint32_t asn = 0;
    std::string org;
    std::string rir_country;
    std::string edge_country;

    bool requires_human_verify() const {
        return category == "datacenter" || category == "broadcast";
    }
};

// 新生成的 3×3 栅格人机验证题（全部图片在服务端动态光栅化，不含 DOM 文本提示）
struct CaptchaPayload {
    std::string challenge_id;
    std::string prompt;
    std::string target_label;
    std::vector<std::string> tiles_data_uri; // 9 张 data:image/jpeg;base64,...
    std::string pow_salt;
    int pow_bits = 12;
    int min_ms = 700;
};

// 人机验证校验结果
struct CaptchaVerifyResult {
    bool ok = false;
    bool retryable = true;
    std::string error;
};

// 客户端 IP 属性分类器：基于权威 BGP/RIR DNS（Team Cymru）与机房 ASN/关键字规则，带内存 TTL 缓存
class IpClassifier {
public:
    IpRiskInfo classify(const std::string& client_ip, const std::string& cf_country);

private:
    struct CacheEntry {
        IpRiskInfo info;
        int64_t expires_at = 0;
    };
    struct AsnOrgEntry {
        std::string org;
        int64_t expires_at = 0;
    };

    std::string lookup_asn_org(uint32_t asn);

    std::mutex mtx_;
    std::unordered_map<std::string, CacheEntry> prefix_cache_;
    std::unordered_map<uint32_t, AsnOrgEntry> asn_cache_;
};

// 自研 Google reCAPTCHA 风格 3×3 栅格图像人机验证管理器（含 SHA-256 PoW 与耗时校验）
class HumanCaptchaManager {
public:
    CaptchaPayload create_challenge(const std::string& user_id, const std::string& client_ip);
    CaptchaVerifyResult verify(const std::string& user_id,
                               const std::string& client_ip,
                               const std::string& challenge_id,
                               const std::vector<int>& selected_indices,
                               const std::string& pow_nonce);

private:
    struct PendingChallenge {
        std::string user_id;
        uint16_t correct_mask = 0;
        std::string pow_salt;
        int pow_bits = 12;
        int64_t created_ms = 0;
        int64_t expires_ms = 0;
        int tries_left = 3;
    };

    std::mutex mtx_;
    std::unordered_map<std::string, PendingChallenge> pending_;
};

// 滑动窗口限流器（按 IP + 动作桶防爆破、防批量注册与防刷接口）
class SlidingRateLimiter {
public:
    bool allow(const std::string& key, int max_requests, int window_sec, int& retry_after_sec);

private:
    std::mutex mtx_;
    std::unordered_map<std::string, std::deque<int64_t>> buckets_;
};

// 邮箱白名单校验与防小号归一化结果（仅支持 QQ / 网易 / Google / 微软 Outlook 邮箱）
struct EmailCheckResult {
    bool ok = false;
    std::string error;
    std::string display_email;
    std::string normalized_email;
    std::string provider;
};

EmailCheckResult validate_and_normalize_email(const std::string& raw);

// 反向收信邮箱验证挑战信息（由 Cloudflare Email Worker 收信校验 SPF/DKIM 后回调确认）
struct EmailChallengeInfo {
    bool ok = false;
    std::string error;
    int retry_after_sec = 0;
    std::string challenge_id;
    std::string code;
    std::string verify_address;
    std::string display_email;
    std::string normalized_email;
    std::string purpose;
    int expires_in_sec = 600;
};

struct EmailChallengeStatus {
    bool found = false;
    bool verified = false;
    bool expired = false;
    bool consumed = false;
    std::string display_email;
    std::string purpose;
};

class EmailVerifyManager {
public:
    EmailChallengeInfo start_challenge(const std::string& normalized_email,
                                       const std::string& display_email,
                                       const std::string& purpose,
                                       const std::string& client_ip,
                                       const std::string& verify_address);
    bool confirm_webhook(const std::string& raw_from_email, const std::string& raw_code, bool auth_passed);
    EmailChallengeStatus status(const std::string& challenge_id);
    bool consume_verified(const std::string& challenge_id,
                          const std::string& expected_normalized_email,
                          const std::string& expected_purpose,
                          std::string& out_error);

private:
    struct PendingEmailChallenge {
        std::string challenge_id;
        std::string normalized_email;
        std::string display_email;
        std::string purpose;
        std::string code;
        int64_t created_ms = 0;
        int64_t expires_ms = 0;
        bool verified = false;
        bool consumed = false;
    };

    std::mutex mtx_;
    std::unordered_map<std::string, PendingEmailChallenge> pending_;
    std::unordered_map<std::string, int64_t> last_start_ms_;
};

} // namespace sakura::sec
