#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace sakura::crypto {

constexpr int kDefaultPbkdf2Iterations = 210000;

// 与 .NET PasswordHasher.cs 完全二进制兼容（PBKDF2-HMAC-SHA256，16B 盐，32B 密钥，Base64 编码）
std::pair<std::string, std::string> hash_password(const std::string& password,
                                                  int iterations = kDefaultPbkdf2Iterations);
bool verify_password(const std::string& password,
                     const std::string& hash_b64,
                     const std::string& salt_b64,
                     int iterations = kDefaultPbkdf2Iterations);

// 随机口令与随机 ID（CSPRNG）
std::string generate_password(size_t length = 16);
std::string random_hex(size_t num_bytes = 16);
std::string random_base64url(size_t num_bytes = 24);

// SHA-256 哈希
std::string sha256_hex(const std::string& data);
std::string sha256_file_prefix16_hex(const std::string& file_path);
std::string legacy_full_file_hash(const std::string& file_path);

// HMAC-SHA256 签名会话令牌（与前端 Cookie 无缝配合）
std::string hmac_sha256_base64url(const std::string& key, const std::string& msg);
std::string sign_token(const std::string& key, const std::string& payload_json);
bool verify_token(const std::string& key, const std::string& token, std::string& out_payload);

// 常量时间比较
bool constant_time_eq(const std::string& a, const std::string& b);

// Base64 / Base64URL 编解码
std::string base64_encode(const uint8_t* data, size_t len);
std::vector<uint8_t> base64_decode(const std::string& in);
std::string base64url_encode(const std::string& in);
std::string base64url_decode(const std::string& in);

} // namespace sakura::crypto
