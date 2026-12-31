#include "paths.hpp"
#include "crypto.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>
#include <openssl/rand.h>
#include <openssl/sha.h>

#include <algorithm>
#include <fstream>
#include <limits>
#include <memory>
#include <stdexcept>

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

} // namespace sakura::crypto
