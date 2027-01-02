#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace sakura::crypto {

constexpr int kDefaultPbkdf2Iterations = 210000;

// 静态字段加密（enc:v1:<iv>:<ct>:<tag>，AES-256-GCM）与主密钥解析
std::vector<uint8_t> resolve_or_init_data_key(const std::filesystem::path& data_dir);
std::string encrypt_field_at_rest(const std::vector<uint8_t>& key32, const std::string& plaintext);
std::string decrypt_field_at_rest(const std::vector<uint8_t>& key32, const std::string& value);

// 兼容既有的 PBKDF2-HMAC-SHA256 口令存储格式（16 字节随机盐、32 字节派生密钥、Base64 编码）
std::pair<std::string, std::string> hash_password(const std::string& password,
                                                  int iterations = kDefaultPbkdf2Iterations);
bool verify_password(const std::string& password,
                     const std::string& hash_b64,
                     const std::string& salt_b64,
                     int iterations = kDefaultPbkdf2Iterations);

// 随机口令与随机 ID（CSPRNG）
std::string generate_password(size_t length = 16);
uint32_t random_u32();
std::string random_hex(size_t num_bytes = 16);
std::string random_base64url(size_t num_bytes = 24);

// SHA-256 哈希
std::string sha256_hex(const std::string& data);
std::vector<uint8_t> sha256_bytes(const std::string& data);
std::string sha256_file_prefix16_hex(const std::string& file_path);
std::string legacy_full_file_hash(const std::string& file_path);

// AES-256-GCM 认证加密（12 字节随机 IV、16 字节认证标签）
bool aes256_gcm_encrypt(const std::vector<uint8_t>& key32,
                        const uint8_t* pt, size_t pt_len,
                        std::vector<uint8_t>& out_iv12,
                        std::vector<uint8_t>& out_ct,
                        std::vector<uint8_t>& out_tag16);
bool aes256_gcm_encrypt_inplace(const std::vector<uint8_t>& key32,
                                uint8_t* data, size_t len,
                                uint8_t out_iv12[12],
                                uint8_t out_tag16[16]);
bool aes256_gcm_decrypt(const std::vector<uint8_t>& key32,
                        const uint8_t* iv12,
                        const uint8_t* ct, size_t ct_len,
                        const uint8_t* tag16,
                        std::vector<uint8_t>& out_pt);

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
