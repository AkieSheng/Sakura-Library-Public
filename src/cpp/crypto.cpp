#include "paths.hpp"
#include "crypto.hpp"
#include "util.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <stdexcept>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace sakura::crypto {

// 安全：随机数必须来自 OpenSSL CSPRNG（RAND_bytes），失败直接抛异常，禁止回退到弱随机源。
static void fill_random(uint8_t* data, int len) {
    if (RAND_bytes(data, len) != 1) {
        throw std::runtime_error("RAND_bytes failed");
    }
}

static std::vector<uint8_t> random_bytes(size_t len) {
    if (len > static_cast<size_t>(std::numeric_limits<int>::max())) {
        throw std::runtime_error("RAND_bytes length exceeds INT_MAX");
    }
    std::vector<uint8_t> bytes(len);
    if (!bytes.empty()) fill_random(bytes.data(), static_cast<int>(bytes.size()));
    return bytes;
}

static std::string to_hex(const uint8_t* buf, size_t len) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(kHex[buf[i] >> 4]);
        out.push_back(kHex[buf[i] & 0x0F]);
    }
    return out;
}

std::string base64_encode(const uint8_t* data, size_t len) {
    if (len == 0) return "";
    if (len > static_cast<size_t>(std::numeric_limits<int>::max() / 4) * 3) {
        throw std::runtime_error("EVP_EncodeBlock input exceeds the supported length");
    }
    std::string out(4 * ((len + 2) / 3) + 1, '\0');
    int n = EVP_EncodeBlock(reinterpret_cast<unsigned char*>(out.data()), data, static_cast<int>(len));
    if (n <= 0) throw std::runtime_error("EVP_EncodeBlock failed");
    out.resize(static_cast<size_t>(n));
    return out;
}

std::vector<uint8_t> base64_decode(const std::string& in) {
    if (in.empty()) return {};
    std::string clean;
    clean.reserve(in.size());
    for (char c : in) {
        if (c != '\r' && c != '\n' && c != ' ' && c != '\t') clean.push_back(c);
    }
    if (clean.empty() || clean.size() % 4 != 0) return {};
    size_t pad = 0;
    if (clean.size() >= 1 && clean.back() == '=') ++pad;
    if (clean.size() >= 2 && clean[clean.size() - 2] == '=') ++pad;
    std::vector<uint8_t> out((clean.size() / 4) * 3);
    int n = EVP_DecodeBlock(out.data(),
                            reinterpret_cast<const unsigned char*>(clean.data()),
                            static_cast<int>(clean.size()));
    if (n < 0) return {};
    if (static_cast<size_t>(n) < pad) return {};
    out.resize(static_cast<size_t>(n) - pad);
    return out;
}

std::string base64url_encode(const std::string& in) {
    std::string b64 = base64_encode(reinterpret_cast<const uint8_t*>(in.data()), in.size());
    for (char& c : b64) {
        if (c == '+') c = '-';
        else if (c == '/') c = '_';
    }
    while (!b64.empty() && b64.back() == '=') b64.pop_back();
    return b64;
}

std::string base64url_decode(const std::string& in) {
    std::string b64 = in;
    for (char& c : b64) {
        if (c == '-') c = '+';
        else if (c == '_') c = '/';
    }
    while (b64.size() % 4 != 0) b64.push_back('=');
    auto bytes = base64_decode(b64);
    return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

std::pair<std::string, std::string> hash_password(const std::string& password, int iterations) {
    uint8_t salt[16];
    uint8_t key[32];
    fill_random(salt, sizeof(salt));
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          salt, sizeof(salt), iterations, EVP_sha256(),
                          sizeof(key), key) != 1) {
        throw std::runtime_error("PKCS5_PBKDF2_HMAC failed while hashing password");
    }
    return {base64_encode(key, sizeof(key)), base64_encode(salt, sizeof(salt))};
}

bool verify_password(const std::string& password,
                     const std::string& hash_b64,
                     const std::string& salt_b64,
                     int iterations) {
    if (hash_b64.empty() || salt_b64.empty() || iterations <= 0) return false;
    auto salt = base64_decode(salt_b64);
    auto expected = base64_decode(hash_b64);
    if (salt.empty() || expected.empty()) return false;
    std::vector<uint8_t> actual(expected.size());
    if (PKCS5_PBKDF2_HMAC(password.data(), static_cast<int>(password.size()),
                          salt.data(), static_cast<int>(salt.size()),
                          iterations, EVP_sha256(),
                          static_cast<int>(actual.size()), actual.data()) != 1) {
        throw std::runtime_error("PKCS5_PBKDF2_HMAC failed while verifying password");
    }
    // 安全：口令派生值必须使用常量时间比较防时序侧信道。
    return CRYPTO_memcmp(actual.data(), expected.data(), expected.size()) == 0;
}

std::string generate_password(size_t length) {
    static const char kAlpha[] = "abcdefghijkmnopqrstuvwxyzABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    constexpr size_t kN = sizeof(kAlpha) - 1;
    constexpr size_t limit = 256 - (256 % kN);
    std::string out;
    out.reserve(length);
    uint8_t rnd[64];
    while (out.size() < length) {
        fill_random(rnd, sizeof(rnd));
        for (uint8_t b : rnd) {
            if (b < limit) out.push_back(kAlpha[b % kN]);
            if (out.size() == length) break;
        }
    }
    return out;
}

uint32_t random_u32() {
    uint32_t value = 0;
    fill_random(reinterpret_cast<uint8_t*>(&value), sizeof(value));
    return value;
}

std::string random_hex(size_t num_bytes) {
    const auto rnd = random_bytes(num_bytes);
    return to_hex(rnd.data(), rnd.size());
}

std::string random_base64url(size_t num_bytes) {
    if (num_bytes == 0) return "";
    const auto rnd = random_bytes(num_bytes);
    return base64url_encode(std::string(reinterpret_cast<const char*>(rnd.data()), rnd.size()));
}

std::string sha256_hex(const std::string& data) {
    uint8_t digest[SHA256_DIGEST_LENGTH];
    if (SHA256(reinterpret_cast<const uint8_t*>(data.data()), data.size(), digest) == nullptr) {
        throw std::runtime_error("SHA256 failed");
    }
    return to_hex(digest, sizeof(digest));
}

std::vector<uint8_t> sha256_bytes(const std::string& data) {
    std::vector<uint8_t> digest(SHA256_DIGEST_LENGTH);
    if (SHA256(reinterpret_cast<const uint8_t*>(data.data()), data.size(), digest.data()) == nullptr) {
        throw std::runtime_error("SHA256 failed");
    }
    return digest;
}

bool aes256_gcm_encrypt_inplace(const std::vector<uint8_t>& key32,
                                uint8_t* data, size_t len,
                                uint8_t out_iv12[12],
                                uint8_t out_tag16[16]) {
    if (key32.size() != 32 || !out_iv12 || !out_tag16 ||
        (len > 0 && !data) || len > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    fill_random(out_iv12, 12);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!ctx) return false;
    int out_len = 0;
    if (EVP_EncryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) return false;
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1) return false;
    if (EVP_EncryptInit_ex(ctx.get(), nullptr, nullptr, key32.data(), out_iv12) != 1) return false;
    if (len > 0) {
        if (EVP_EncryptUpdate(ctx.get(), data, &out_len, data, static_cast<int>(len)) != 1) return false;
    }
    int fin_len = 0;
    if (EVP_EncryptFinal_ex(ctx.get(), data ? (data + out_len) : nullptr, &fin_len) != 1) return false;
    return EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_GET_TAG, 16, out_tag16) == 1;
}

bool aes256_gcm_encrypt(const std::vector<uint8_t>& key32,
                        const uint8_t* pt, size_t pt_len,
                        std::vector<uint8_t>& out_iv12,
                        std::vector<uint8_t>& out_ct,
                        std::vector<uint8_t>& out_tag16) {
    out_iv12.clear();
    out_ct.clear();
    out_tag16.clear();
    if (key32.size() != 32 || (pt_len > 0 && !pt) ||
        pt_len > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    std::vector<uint8_t> iv(12);
    std::vector<uint8_t> ct(pt_len);
    if (pt_len > 0) std::copy_n(pt, pt_len, ct.data());
    std::vector<uint8_t> tag(16);
    if (!aes256_gcm_encrypt_inplace(key32, ct.data(), ct.size(), iv.data(), tag.data())) return false;
    out_iv12 = std::move(iv);
    out_ct = std::move(ct);
    out_tag16 = std::move(tag);
    return true;
}

bool aes256_gcm_decrypt(const std::vector<uint8_t>& key32,
                        const uint8_t* iv12,
                        const uint8_t* ct, size_t ct_len,
                        const uint8_t* tag16,
                        std::vector<uint8_t>& out_pt) {
    out_pt.clear();
    if (key32.size() != 32 || !iv12 || !tag16 || (ct_len > 0 && !ct) ||
        ct_len > static_cast<size_t>(std::numeric_limits<int>::max())) return false;
    std::vector<uint8_t> pt(ct_len);
    std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)> ctx(EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free);
    if (!ctx) return false;
    int len = 0;
    if (EVP_DecryptInit_ex(ctx.get(), EVP_aes_256_gcm(), nullptr, nullptr, nullptr) != 1) return false;
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_IVLEN, 12, nullptr) != 1) return false;
    if (EVP_DecryptInit_ex(ctx.get(), nullptr, nullptr, key32.data(), iv12) != 1) return false;
    size_t total = 0;
    if (ct_len > 0) {
        if (EVP_DecryptUpdate(ctx.get(), pt.data(), &len, ct, static_cast<int>(ct_len)) != 1) return false;
        total = static_cast<size_t>(len);
    }
    if (EVP_CIPHER_CTX_ctrl(ctx.get(), EVP_CTRL_GCM_SET_TAG, 16, const_cast<uint8_t*>(tag16)) != 1) return false;
    if (EVP_DecryptFinal_ex(ctx.get(), pt.data() + total, &len) <= 0) return false;
    pt.resize(total + static_cast<size_t>(len));
    out_pt = std::move(pt);
    return true;
}

std::string sha256_file_prefix16_hex(const std::string& file_path) {
    const auto path = path_from_utf8(file_path);
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    const auto length = ifs.tellg();
    if (length < 0) return "";
    auto size = static_cast<uint64_t>(length);
    const auto sample = static_cast<std::streamsize>(std::min<uint64_t>(size, 65536));
    std::string payload(8 + sample, '\0');
    for (int i = 0; i < 8; ++i) {
        payload[i] = static_cast<char>(size & 0xff);
        size >>= 8;
    }
    if (!ifs.seekg(0) || !ifs.read(payload.data() + 8, sample)) return "";
    return sha256_hex(payload).substr(0, 32);
}

std::string legacy_full_file_hash(const std::string& file_path) {
    const auto path = path_from_utf8(file_path);
    std::ifstream input(path, std::ios::binary);
    if (!input) return "";
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
    if (!ctx) throw std::runtime_error("EVP_MD_CTX_new failed");
    if (EVP_DigestInit_ex(ctx.get(), EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("EVP_DigestInit_ex failed");
    }
    char buffer[65536];
    while (input) {
        input.read(buffer, sizeof(buffer));
        if (input.gcount() > 0 && EVP_DigestUpdate(ctx.get(), buffer, input.gcount()) != 1) {
            throw std::runtime_error("EVP_DigestUpdate failed");
        }
    }
    if (!input.eof() || input.bad()) return "";
    uint8_t digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(ctx.get(), digest, &length) != 1) {
        throw std::runtime_error("EVP_DigestFinal_ex failed");
    }
    return to_hex(digest, 16);
}

std::string hmac_sha256_base64url(const std::string& key, const std::string& msg) {
    uint8_t mac[EVP_MAX_MD_SIZE];
    unsigned int len = 0;
    if (HMAC(EVP_sha256(),
             key.data(), static_cast<int>(key.size()),
             reinterpret_cast<const unsigned char*>(msg.data()), msg.size(),
             mac, &len) == nullptr) {
        throw std::runtime_error("HMAC-SHA256 failed");
    }
    return base64url_encode(std::string(reinterpret_cast<const char*>(mac), len));
}

std::string sign_token(const std::string& key, const std::string& payload_json) {
    std::string b64 = base64url_encode(payload_json);
    std::string sig = hmac_sha256_base64url(key, b64);
    return b64 + "." + sig;
}

bool verify_token(const std::string& key, const std::string& token, std::string& out_payload) {
    auto dot = token.find('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= token.size()) return false;
    std::string b64 = token.substr(0, dot);
    std::string sig = token.substr(dot + 1);
    std::string expected = hmac_sha256_base64url(key, b64);
    if (!constant_time_eq(sig, expected)) return false;
    out_payload = base64url_decode(b64);
    return !out_payload.empty();
}

bool constant_time_eq(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return CRYPTO_memcmp(a.data(), b.data(), a.size()) == 0;
}

static bool parse_hex_key32(const std::string& s, std::vector<uint8_t>& out) {
    if (s.size() != 64) return false;
    std::vector<uint8_t> bytes(32);
    auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < 32; ++i) {
        int hi = nib(s[i * 2]);
        int lo = nib(s[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        bytes[i] = static_cast<uint8_t>((hi << 4) | lo);
    }
    out = std::move(bytes);
    return true;
}

static std::string trim_ascii(std::string s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
    return s;
}

static std::vector<uint8_t> parse_master_key(const std::string& raw) {
    const std::string clean = trim_ascii(raw);
    std::vector<uint8_t> key;
    if (parse_hex_key32(clean, key)) return key;
    auto b64 = base64_decode(clean);
    if (b64.size() == 32) return b64;
    auto b64u_str = base64url_decode(clean);
    if (b64u_str.size() == 32) {
        return std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(b64u_str.data()),
                                    reinterpret_cast<const uint8_t*>(b64u_str.data()) + 32);
    }
    throw std::runtime_error("Invalid data master key format (expected 64-char hex or 32-byte base64)");
}

std::vector<uint8_t> resolve_or_init_data_key(const std::filesystem::path& data_dir) {
    if (const char* env_key = std::getenv("SAKURA_DATA_KEY"); env_key && *env_key) {
        return parse_master_key(env_key);
    }
    if (const char* env_file = std::getenv("SAKURA_DATA_KEY_FILE"); env_file && *env_file) {
        std::ifstream in(path_from_utf8(env_file), std::ios::binary);
        if (!in) throw std::runtime_error("Cannot open SAKURA_DATA_KEY_FILE");
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return parse_master_key(content);
    }
    const auto key_path = data_dir / ".data-master.key";
    std::error_code ec;
    if (std::filesystem::exists(key_path, ec)) {
        std::ifstream in(key_path, std::ios::binary);
        if (!in) throw std::runtime_error("Cannot read data/.data-master.key");
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        return parse_master_key(content);
    }
    std::filesystem::create_directories(data_dir, ec);
    const std::string generated = random_hex(32);
#ifndef _WIN32
    const auto tmp_path = data_dir / (".data-master.key.tmp." + random_hex(6));
    const int fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) throw std::runtime_error("Cannot create temporary data master key file");
    size_t written = 0;
    while (written < generated.size()) {
        const ssize_t n = ::write(fd, generated.data() + written, generated.size() - written);
        if (n <= 0) {
            ::close(fd);
            ::unlink(tmp_path.c_str());
            throw std::runtime_error("Failed writing data/.data-master.key");
        }
        written += static_cast<size_t>(n);
    }
    ::fsync(fd);
    ::close(fd);
    if (::rename(tmp_path.c_str(), key_path.c_str()) != 0) {
        ::unlink(tmp_path.c_str());
        throw std::runtime_error("Failed finalizing data/.data-master.key");
    }
#else
    const auto tmp_path = data_dir / (".data-master.key.tmp." + random_hex(6));
    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot create temporary data/.data-master.key");
        out.write(generated.data(), static_cast<std::streamsize>(generated.size()));
        out.close();
        if (!out) {
            std::filesystem::remove(tmp_path, ec);
            throw std::runtime_error("Failed writing data/.data-master.key");
        }
    }
    if (!sakura::util::replace_file_atomic(tmp_path, key_path, ec)) {
        std::filesystem::remove(tmp_path, ec);
        throw std::runtime_error("Failed finalizing data/.data-master.key");
    }
#endif
    return parse_master_key(generated);
}

std::string encrypt_field_at_rest(const std::vector<uint8_t>& key32, const std::string& plaintext) {
    if (plaintext.empty()) return "";
    std::vector<uint8_t> iv, ct, tag;
    if (!aes256_gcm_encrypt(key32, reinterpret_cast<const uint8_t*>(plaintext.data()), plaintext.size(), iv, ct, tag)) {
        throw std::runtime_error("Failed to encrypt field at rest");
    }
    return "enc:v1:" +
           base64url_encode(std::string(reinterpret_cast<const char*>(iv.data()), iv.size())) + ":" +
           base64url_encode(std::string(reinterpret_cast<const char*>(ct.data()), ct.size())) + ":" +
           base64url_encode(std::string(reinterpret_cast<const char*>(tag.data()), tag.size()));
}

std::string decrypt_field_at_rest(const std::vector<uint8_t>& key32, const std::string& value) {
    if (!value.starts_with("enc:v1:")) return value;
    const auto p1 = value.find(':', 7);
    if (p1 == std::string::npos) throw std::runtime_error("Malformed enc:v1 field");
    const auto p2 = value.find(':', p1 + 1);
    if (p2 == std::string::npos || value.find(':', p2 + 1) != std::string::npos) {
        throw std::runtime_error("Malformed enc:v1 field");
    }
    const std::string iv_s = base64url_decode(value.substr(7, p1 - 7));
    const std::string ct_s = base64url_decode(value.substr(p1 + 1, p2 - p1 - 1));
    const std::string tag_s = base64url_decode(value.substr(p2 + 1));
    if (iv_s.size() != 12 || tag_s.size() != 16) {
        throw std::runtime_error("Malformed enc:v1 envelope length");
    }
    std::vector<uint8_t> pt;
    if (!aes256_gcm_decrypt(key32,
                            reinterpret_cast<const uint8_t*>(iv_s.data()),
                            reinterpret_cast<const uint8_t*>(ct_s.data()), ct_s.size(),
                            reinterpret_cast<const uint8_t*>(tag_s.data()),
                            pt)) {
        throw std::runtime_error("Failed to decrypt enc:v1 field (wrong master key or corrupted data)");
    }
    return std::string(reinterpret_cast<const char*>(pt.data()), pt.size());
}

} // namespace sakura::crypto
