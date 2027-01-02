#include "security_shield.hpp"
#include "crypto.hpp"
#include "image_ops.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <fstream>
#include <random>
#include <sstream>
#include <stdexcept>
#include <unordered_set>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "util.hpp"

namespace sakura::sec {

namespace {

int64_t now_sec() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

unsigned random_below(unsigned bound) {
    if (bound <= 1) return 0;
    const uint64_t limit = (uint64_t{1} << 32) - ((uint64_t{1} << 32) % bound);
    uint32_t value = 0;
    do {
        value = crypto::random_u32();
    } while (value >= limit);
    return value % bound;
}

template <typename Map, typename Timestamp>
void evict_if_full(Map& entries, size_t cap, int64_t expired_before, Timestamp timestamp) {
    if (entries.size() < cap) return;
    std::erase_if(entries, [&](const auto& entry) { return timestamp(entry.second) <= expired_before; });
    if (entries.size() < cap) return;

    std::vector<typename Map::iterator> oldest;
    oldest.reserve(entries.size());
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        oldest.push_back(it);
    }
    std::sort(oldest.begin(), oldest.end(), [&](auto left, auto right) {
        return timestamp(left->second) < timestamp(right->second);
    });
    const size_t count = oldest.size() / 4;
    for (size_t i = 0; i < count; ++i) {
        entries.erase(oldest[i]);
    }
}

bool is_private_or_local_ipv4(const uint8_t b[4]) {
    if (b[0] == 10 || b[0] == 127 || b[0] == 0) return true;
    if (b[0] == 172 && b[1] >= 16 && b[1] <= 31) return true;
    if (b[0] == 192 && b[1] == 168) return true;
    if (b[0] == 169 && b[1] == 254) return true;
    if (b[0] == 100 && b[1] >= 64 && b[1] <= 127) return true;
    return false;
}

bool is_private_or_local_ipv6(const uint8_t b[16]) {
    bool all_zero = true;
    for (int i = 0; i < 15; ++i) if (b[i] != 0) { all_zero = false; break; }
    if (all_zero && (b[15] == 0 || b[15] == 1)) return true; // :: and ::1
    if ((b[0] & 0xFE) == 0xFC) return true; // fc00::/7
    if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80) return true; // fe80::/10
    return false;
}

#ifndef _WIN32
std::vector<std::string> system_dns_servers() {
    std::vector<std::string> servers;
    std::ifstream ifs("/etc/resolv.conf");
    std::string line;
    while (std::getline(ifs, line)) {
        std::istringstream iss(line);
        std::string kw, ip;
        if (iss >> kw >> ip && kw == "nameserver") {
            in_addr v4{};
            if (::inet_pton(AF_INET, ip.c_str(), &v4) == 1) servers.push_back(ip);
        }
    }
    servers.push_back("1.1.1.1");
    servers.push_back("8.8.8.8");
    return servers;
}

bool skip_dns_name(const uint8_t* msg, size_t len, size_t& pos) {
    int hops = 0;
    while (pos < len) {
        uint8_t c = msg[pos];
        if (c == 0) { ++pos; return true; }
        if ((c & 0xC0) == 0xC0) {
            if (pos + 2 > len) return false;
            pos += 2;
            return true;
        }
        if (++hops > 64 || pos + 1 + c > len) return false;
        pos += 1 + c;
    }
    return false;
}

// UDP DNS TXT 查询最多尝试 2 台 DNS 服务器，每台等待响应最多 900 ms。Windows 上返回空字符串。
std::string query_dns_txt(const std::string& domain) {
    if (domain.empty() || domain.size() > 240) return "";
    std::vector<uint8_t> pkt;
    pkt.reserve(64 + domain.size());

    const uint16_t txid = static_cast<uint16_t>(crypto::random_u32() & 0xFFFFu);
    pkt.push_back(static_cast<uint8_t>(txid >> 8));
    pkt.push_back(static_cast<uint8_t>(txid & 0xFF));
    // 标准 DNS 查询，RD=1
    pkt.push_back(0x01); pkt.push_back(0x00);
    pkt.push_back(0x00); pkt.push_back(0x01); // QDCOUNT=1
    pkt.push_back(0x00); pkt.push_back(0x00);
    pkt.push_back(0x00); pkt.push_back(0x00);
    pkt.push_back(0x00); pkt.push_back(0x00);

    size_t start = 0;
    while (start < domain.size()) {
        size_t dot = domain.find('.', start);
        if (dot == std::string::npos) dot = domain.size();
        size_t seg = dot - start;
        if (seg == 0 || seg > 63) return "";
        pkt.push_back(static_cast<uint8_t>(seg));
        for (size_t i = start; i < dot; ++i) pkt.push_back(static_cast<uint8_t>(domain[i]));
        start = dot + 1;
    }
    pkt.push_back(0x00);
    pkt.push_back(0x00); pkt.push_back(0x10); // QTYPE=TXT (16)
    pkt.push_back(0x00); pkt.push_back(0x01); // QCLASS=IN (1)

    auto servers = system_dns_servers();
    size_t max_try = std::min<size_t>(servers.size(), 2);
    for (size_t si = 0; si < max_try; ++si) {
#ifdef SOCK_CLOEXEC
        int fd = ::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
#else
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
#endif
        if (fd < 0) continue;
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        if (::inet_pton(AF_INET, servers[si].c_str(), &dst.sin_addr) != 1) {
            ::close(fd);
            continue;
        }
        // 连接 UDP 套接字以限定内核只接收来自目标 DNS 服务器端口 53 的响应，并校验 QR 响应位。
        if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) != 0 ||
            ::send(fd, pkt.data(), pkt.size(), 0) < 0) {
            ::close(fd);
            continue;
        }
        pollfd pfd{fd, POLLIN, 0};
        int ready = ::poll(&pfd, 1, 900);
        if (ready <= 0 || !(pfd.revents & POLLIN)) {
            ::close(fd);
            continue;
        }
        uint8_t resp[1024];
        ssize_t rlen = ::recv(fd, resp, sizeof(resp), 0);
        ::close(fd);
        if (rlen < 12) continue;
        uint16_t rtx = static_cast<uint16_t>((resp[0] << 8) | resp[1]);
        if (rtx != txid || (resp[2] & 0x80) == 0) continue;
        uint16_t qd = static_cast<uint16_t>((resp[4] << 8) | resp[5]);
        uint16_t an = static_cast<uint16_t>((resp[6] << 8) | resp[7]);
        size_t pos = 12;
        bool ok = true;
        for (uint16_t q = 0; q < qd; ++q) {
            if (!skip_dns_name(resp, static_cast<size_t>(rlen), pos) || pos + 4 > static_cast<size_t>(rlen)) {
                ok = false; break;
            }
            pos += 4;
        }
        if (!ok) continue;
        for (uint16_t a = 0; a < an; ++a) {
            if (!skip_dns_name(resp, static_cast<size_t>(rlen), pos) || pos + 10 > static_cast<size_t>(rlen)) break;
            uint16_t rtype = static_cast<uint16_t>((resp[pos] << 8) | resp[pos + 1]);
            uint16_t rdlen = static_cast<uint16_t>((resp[pos + 8] << 8) | resp[pos + 9]);
            pos += 10;
            if (pos + rdlen > static_cast<size_t>(rlen)) break;
            if (rtype == 16 && rdlen > 1) {
                std::string txt;
                size_t end = pos + rdlen;
                size_t p = pos;
                while (p < end) {
                    uint8_t slen = resp[p++];
                    if (p + slen > end) break;
                    txt.append(reinterpret_cast<const char*>(resp + p), slen);
                    p += slen;
                }
                if (!txt.empty()) return txt;
            }
            pos += rdlen;
        }
    }
    return "";
}
#else
std::string query_dns_txt(const std::string&) { return ""; }
#endif

// 常见云服务器、IDC 机房、CDN、VPN 与机场上游 ASN 集合
bool is_known_datacenter_asn(uint32_t asn) {
    static const std::unordered_set<uint32_t> kSet = {
        // 主流公有云厂商 ASN
        16509, 14618, 15169, 396982, 8075, 14061, 20473, 24940, 16276, 63949,
        31898, 45102, 37963, 132203, 45090, 136907, 13335, 209242, 20940, 54113,
        // 常见 VPS、托管机房、代理与中转 ASN
        9009, 212238, 60068, 49505, 51167, 36352, 46562, 29802, 12876, 35540,
        53667, 60781, 28753, 16265, 25820, 906, 54574, 917, 57695, 3258,
        9312, 4785, 21859, 40676, 174, 6939, 149794, 141039, 26925, 44477,
        47583, 46844, 8100, 147049, 199524, 200019, 202425, 398101, 138997,
        139341, 135377, 136787, 137409, 55933, 62240, 394711, 26496, 19871,
        29066, 30633, 32244, 33070, 36007, 40021, 55286, 62563, 63018, 197540,
        204957, 210558, 213230, 399629, 397423, 141995, 137951, 59253, 132815,
    };
    return kSet.contains(asn);
}

bool is_residential_isp_org(const std::string& low_org) {
    static constexpr const char* kIsp[] = {
        "softbank", "kddi", "ntt communications", "ocn ", "so-net", "sony network",
        "nifty", "biglobe", "jcom", "docomo", "rakuten mobile", "arteria",
        "comcast", "verizon", "at&t", "charter", "spectrum", "t-mobile", "cox communications",
        "bt-uk", "deutsche telekom", "orange ", "vodafone", "virgin media", "sky uk",
        "singtel", "starhub", "m1 limited", "telstra", "optus", "rogers", "bell canada",
        "telus", "kt corp", "sk broadband", "lg uplus", "chunghwa", "hinet", "pccw",
        "free sas", "sfr", "swisscom", "kpn ", "ziggo", "telia", "telenor",
    };
    for (const char* k : kIsp) {
        if (low_org.find(k) != std::string::npos) return true;
    }
    return false;
}

bool is_datacenter_org(const std::string& org) {
    if (org.empty()) return false;
    std::string low = sakura::util::to_lower_ascii(org);
    if (is_residential_isp_org(low)) return false;
    static constexpr const char* kKeywords[] = {
        "cloud", "hosting", "datacenter", "data center", "server", "vps", "colo",
        "colocation", "cdn", "proxy", "vpn", "amazon", "aws", "google", "microsoft",
        "digitalocean", "vultr", "choopa", "linode", "hetzner", "ovh", "oracle",
        "contabo", "leaseweb", "m247", "datacamp", "frantech", "buyvm", "bandwagon",
        "it7", "dmit", "misaka", "xtom", "zenlayer", "psychz", "sharktech", "racknerd",
        "colocrossing", "cloudflare", "alibaba", "tencent", "huawei", "ucloud",
        "dedipath", "quadranet", "packethub", "scaleway", "kamatera", "ionos", "gcore",
        "bunny", "fastly", "akamai", "hostinger", "godaddy", "namecheap", "greencloud",
        "virmach", "interserver", "hytron", "akari", "kirino", "stark industries",
        "cogent", "hurricane electric", "anexia", "netcup", "myloc", "worldstream",
    };
    for (const char* kw : kKeywords) {
        if (low.find(kw) != std::string::npos) return true;
    }
    return false;
}

bool is_valid_iso2(const std::string& cc) {
    return cc.size() == 2 &&
           std::isalpha(static_cast<unsigned char>(cc[0])) &&
           std::isalpha(static_cast<unsigned char>(cc[1])) &&
           cc != "XX" && cc != "ZZ" && cc != "EU" && cc != "T1";
}

} // namespace

std::string IpClassifier::lookup_asn_org(uint32_t asn) {
    if (asn == 0) return "";
    const int64_t now = now_sec();
    {
        std::lock_guard lk(mtx_);
        auto it = asn_cache_.find(asn);
        if (it != asn_cache_.end() && it->second.expires_at > now) return it->second.org;
    }
    std::string txt = query_dns_txt("AS" + std::to_string(asn) + ".asn.cymru.com");
    std::string org;
    if (!txt.empty()) {
        // Format: "14061 | US | arin | 2012-09-25 | DIGITALOCEAN-ASN - DigitalOcean, LLC, US"
        auto last_bar = txt.rfind('|');
        if (last_bar != std::string::npos) org = sakura::util::trim(std::string_view(txt).substr(last_bar + 1));
    }
    std::lock_guard lk(mtx_);
    evict_if_full(asn_cache_, 4096, now_sec(), [](const auto& entry) { return entry.expires_at; });
    asn_cache_[asn] = AsnOrgEntry{org, now + (org.empty() ? 300 : 86400)};
    return org;
}

IpRiskInfo IpClassifier::classify(const std::string& client_ip, const std::string& cf_country_raw) {
    IpRiskInfo res;
    res.edge_country = sakura::util::to_upper_ascii(sakura::util::trim(cf_country_raw));
    if (res.edge_country == "T1") {
        res.category = "datacenter";
        res.label = "匿名代理 / Tor 出口";
        return res;
    }
    if (client_ip.empty()) return res;

    in_addr v4{};
    in6_addr v6{};
    bool is_v4 = (::inet_pton(AF_INET, client_ip.c_str(), &v4) == 1);
    bool is_v6 = !is_v4 && (::inet_pton(AF_INET6, client_ip.c_str(), &v6) == 1);
    if (!is_v4 && !is_v6) return res;

    std::string prefix_key;
    std::string qdomain;
    if (is_v4) {
        const auto* b = reinterpret_cast<const uint8_t*>(&v4.s_addr);
        if (is_private_or_local_ipv4(b)) return res;
        prefix_key = "4:" + std::to_string(b[0]) + "." + std::to_string(b[1]) + "." +
                     std::to_string(b[2]) + "|" + res.edge_country;
        qdomain = std::to_string(b[3]) + "." + std::to_string(b[2]) + "." +
                  std::to_string(b[1]) + "." + std::to_string(b[0]) + ".origin.asn.cymru.com";
    } else {
        const auto* b = v6.s6_addr;
        if (is_private_or_local_ipv6(b)) return res;
        static constexpr char kHex[] = "0123456789abcdef";
        std::string p48;
        for (int i = 0; i < 6; ++i) {
            p48.push_back(kHex[b[i] >> 4]);
            p48.push_back(kHex[b[i] & 0x0F]);
        }
        prefix_key = "6:" + p48 + "|" + res.edge_country;
        for (int i = 15; i >= 0; --i) {
            qdomain.push_back(kHex[b[i] & 0x0F]);
            qdomain.push_back('.');
            qdomain.push_back(kHex[b[i] >> 4]);
            qdomain.push_back('.');
        }
        qdomain += "origin6.asn.cymru.com";
    }

    const int64_t now = now_sec();
    {
        std::lock_guard lk(mtx_);
        auto it = prefix_cache_.find(prefix_key);
        if (it != prefix_cache_.end() && it->second.expires_at > now) return it->second.info;
    }

    std::string txt = query_dns_txt(qdomain);
    bool resolved = false;
    if (!txt.empty()) {
        // Format: "14061 | 104.248.0.0/20 | US | arin | 2018-08-06"
        std::vector<std::string> parts;
        std::istringstream iss(txt);
        std::string seg;
        while (std::getline(iss, seg, '|')) parts.push_back(sakura::util::trim(seg));
        if (parts.size() >= 3) {
            std::istringstream asn_ss(parts[0]);
            uint32_t asn = 0;
            if (asn_ss >> asn && asn > 0) {
                res.asn = asn;
                res.rir_country = sakura::util::to_upper_ascii(parts[2]);
                res.org = lookup_asn_org(asn);
                resolved = true;
            }
        }
    }

    if (resolved) {
        if (is_known_datacenter_asn(res.asn) || is_datacenter_org(res.org)) {
            res.category = "datacenter";
            res.label = "机房 / 机场 IP";
        } else if (is_valid_iso2(res.rir_country) && is_valid_iso2(res.edge_country) &&
                   res.rir_country != res.edge_country) {
            res.category = "broadcast";
            res.label = "广播 IP（注册地 " + res.rir_country + " → 出口 " + res.edge_country + "）";
        } else {
            res.category = "residential";
            res.label = "常规原生 IP";
        }
    }

    std::lock_guard lk(mtx_);
    evict_if_full(prefix_cache_, 8192, now_sec(), [](const auto& entry) { return entry.expires_at; });
    prefix_cache_[prefix_key] = CacheEntry{res, now + (resolved ? 21600 : 60)};
    return res;
}

// ---------------------------------------------------------------------------
// 3×3 栅格图像人机验证：纯服务端抗锯齿 SDF 绘图 + 随机扭曲/噪声 + JPEG 光栅化
// ---------------------------------------------------------------------------

namespace {

enum class ShapeKind : int {
    Star = 0,
    Heart = 1,
    Moon = 2,
    Diamond = 3,
    Triangle = 4,
    Sakura = 5,
    Count = 6,
};

const char* shape_name_zh(ShapeKind k) {
    switch (k) {
        case ShapeKind::Star: return "五角星";
        case ShapeKind::Heart: return "爱心";
        case ShapeKind::Moon: return "月亮";
        case ShapeKind::Diamond: return "菱形";
        case ShapeKind::Triangle: return "三角形";
        case ShapeKind::Sakura: return "樱花";
        default: return "图形";
    }
}

// 统一归一化到 [-1, 1] 坐标系的带符号距离场（负值代表图形内部）
float shape_sdf(ShapeKind k, float x, float y) {
    switch (k) {
        case ShapeKind::Star: {
            float r = std::hypot(x, y);
            float a = std::atan2(y, x) + 3.14159265f / 2.0f;
            float sector = 3.14159265f * 2.0f / 5.0f;
            float m = std::fmod(a + 3.14159265f * 4.0f, sector) - sector * 0.5f;
            float px = std::abs(r * std::sin(m));
            float py = r * std::cos(m);
            // 连接到五角星尖端 (0, 0.88) 与内凹点 (0.24, 0.34)
            float ax = 0.0f, ay = 0.88f, bx = 0.245f, by = 0.335f;
            float dx = bx - ax, dy = by - ay;
            float t = std::clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
            float cx = ax + t * dx, cy = ay + t * dy;
            float dist = std::hypot(px - cx, py - cy);
            float cross = (px - ax) * dy - (py - ay) * dx;
            return cross > 0.0f ? -dist : dist;
        }
        case ShapeKind::Heart: {
            float hx = x * 1.42f;
            float hy = -(y + 0.06f) * 1.42f;
            float a = hx * hx + hy * hy - 0.92f;
            float v = a * a * a - hx * hx * hy * hy * hy;
            return v * 0.25f;
        }
        case ShapeKind::Moon: {
            float d_outer = std::hypot(x + 0.06f, y) - 0.72f;
            float d_cut = std::hypot(x - 0.28f, y + 0.10f) - 0.58f;
            return std::max(d_outer, -d_cut);
        }
        case ShapeKind::Diamond: {
            return (std::abs(x) * 1.15f + std::abs(y) * 0.92f) - 0.74f;
        }
        case ShapeKind::Triangle: {
            float d1 = 0.866025f * std::abs(x) - 0.5f * (y + 0.62f);
            float d2 = y - 0.52f;
            return std::max(d1, d2);
        }
        case ShapeKind::Sakura: {
            float r = std::hypot(x, y);
            float a = std::atan2(y, x);
            float c5 = std::cos(5.0f * a);
            float p = std::max(0.0f, c5);
            float p6 = p * p * p * p * p * p;
            float petal = 0.56f + 0.24f * c5 - 0.08f * p6;
            return r - petal;
        }
        default: return 1.0f;
    }
}

std::string render_captcha_tile_uri(ShapeKind shape, std::mt19937& rng) {
    constexpr int W = 132;
    constexpr int H = 132;
    std::vector<uint8_t> rgb(static_cast<size_t>(W) * H * 3);

    struct Palette { uint8_t bg0[3]; uint8_t bg1[3]; uint8_t fg[3]; uint8_t acc[3]; };
    static constexpr Palette kPalettes[] = {
        {{246, 240, 252}, {226, 236, 255}, {219, 49, 108}, {140, 165, 220}},
        {{254, 243, 235}, {252, 224, 234}, {38, 102, 214}, {222, 165, 178}},
        {{236, 248, 244}, {226, 238, 252}, {198, 74, 34}, {132, 192, 176}},
        {{244, 244, 254}, {254, 235, 244}, {116, 56, 196}, {182, 160, 218}},
        {{252, 248, 232}, {236, 246, 240}, {24, 134, 114}, {204, 186, 132}},
        {{238, 244, 252}, {248, 234, 246}, {208, 42, 64}, {154, 176, 206}},
    };
    const auto& pal = kPalettes[rng() % std::size(kPalettes)];

    std::uniform_real_distribution<float> ang_dist(-0.52f, 0.52f);
    std::uniform_real_distribution<float> scale_dist(0.82f, 1.04f);
    std::uniform_real_distribution<float> off_dist(-11.0f, 11.0f);
    std::uniform_real_distribution<float> line_y(16.0f, 116.0f);
    std::uniform_real_distribution<float> line_amp(4.0f, 14.0f);
    std::uniform_real_distribution<float> line_freq(0.035f, 0.085f);
    std::uniform_real_distribution<float> line_phase(0.0f, 6.28f);
    std::uniform_int_distribution<int> noise_dist(-7, 7);

    const float angle = ang_dist(rng);
    const float cs = std::cos(angle);
    const float sn = std::sin(angle);
    const float scale = scale_dist(rng);
    const float cx = W * 0.5f + off_dist(rng);
    const float cy = H * 0.5f + off_dist(rng);
    const float inv_r = 1.0f / (37.0f * scale);

    struct Wave { float y0, amp, freq, phase; };
    Wave waves[2] = {
        {line_y(rng), line_amp(rng), line_freq(rng), line_phase(rng)},
        {line_y(rng), line_amp(rng), line_freq(rng), line_phase(rng)},
    };

    for (int py = 0; py < H; ++py) {
        const float ty = static_cast<float>(py) / static_cast<float>(H - 1);
        for (int px = 0; px < W; ++px) {
            const float tx = static_cast<float>(px) / static_cast<float>(W - 1);
            const float g = 0.5f * (tx + ty);
            float r = pal.bg0[0] * (1.0f - g) + pal.bg1[0] * g;
            float gr = pal.bg0[1] * (1.0f - g) + pal.bg1[1] * g;
            float b = pal.bg0[2] * (1.0f - g) + pal.bg1[2] * g;

            // 轻微背景干扰弧线，防像素哈希与模板脚本
            for (const auto& wv : waves) {
                float dy = std::abs(py - (wv.y0 + wv.amp * std::sin(px * wv.freq + wv.phase)));
                if (dy < 1.35f) {
                    float a = 0.28f * (1.0f - dy / 1.35f);
                    r = r * (1.0f - a) + pal.acc[0] * a;
                    gr = gr * (1.0f - a) + pal.acc[1] * a;
                    b = b * (1.0f - a) + pal.acc[2] * a;
                }
            }

            // 轻微阴影
            float sx = (px - cx - 2.5f) * inv_r;
            float sy = (py - cy - 3.0f) * inv_r;
            float rsx = sx * cs + sy * sn;
            float rsy = -sx * sn + sy * cs;
            float sd_shadow = shape_sdf(shape, rsx, rsy);
            if (sd_shadow < 0.05f) {
                float sa = std::clamp((0.05f - sd_shadow) * 8.0f, 0.0f, 0.22f);
                r *= (1.0f - sa);
                gr *= (1.0f - sa);
                b *= (1.0f - sa);
            }

            // 图形主体（平滑抗锯齿）
            float nx = (px - cx) * inv_r;
            float ny = (py - cy) * inv_r;
            float rx = nx * cs + ny * sn;
            float ry = -nx * sn + ny * cs;
            float sd = shape_sdf(shape, rx, ry);
            float alpha = std::clamp(0.5f - sd * 18.0f, 0.0f, 1.0f);
            if (alpha > 0.0f) {
                // 图形内部带轻微光泽渐变
                float hi = 0.92f + 0.14f * (1.0f - ty);
                float fr = std::min(255.0f, pal.fg[0] * hi);
                float fg = std::min(255.0f, pal.fg[1] * hi);
                float fb = std::min(255.0f, pal.fg[2] * hi);
                r = r * (1.0f - alpha) + fr * alpha;
                gr = gr * (1.0f - alpha) + fg * alpha;
                b = b * (1.0f - alpha) + fb * alpha;
            }

            int n = noise_dist(rng);
            uint8_t* dst = rgb.data() + (static_cast<size_t>(py) * W + px) * 3;
            dst[0] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(r)) + n, 0, 255));
            dst[1] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(gr)) + n, 0, 255));
            dst[2] = static_cast<uint8_t>(std::clamp(static_cast<int>(std::lround(b)) + n, 0, 255));
        }
    }

    std::vector<uint8_t> jpeg;
    if (!img::encode_jpeg_rgb_memory(rgb.data(), W, H, 82, jpeg)) return "";
    return "data:image/jpeg;base64," + crypto::base64_encode(jpeg.data(), jpeg.size());
}

bool verify_pow_hex(const std::string& salt, const std::string& nonce, int bits) {
    if (nonce.empty() || nonce.size() > 64) return false;
    std::string hex = crypto::sha256_hex(salt + ":" + nonce);
    int full_nibbles = bits / 4;
    int rem_bits = bits % 4;
    if (static_cast<int>(hex.size()) < full_nibbles + 1) return false;
    for (int i = 0; i < full_nibbles; ++i) {
        if (hex[static_cast<size_t>(i)] != '0') return false;
    }
    if (rem_bits > 0) {
        char c = hex[static_cast<size_t>(full_nibbles)];
        int val = (c >= '0' && c <= '9') ? (c - '0') : (10 + (c - 'a'));
        if ((val >> (4 - rem_bits)) != 0) return false;
    }
    return true;
}

} // namespace

CaptchaPayload HumanCaptchaManager::create_challenge(const std::string& user_id, const std::string& /*client_ip*/) {
    const int target_idx = static_cast<int>(random_below(static_cast<unsigned>(ShapeKind::Count)));
    const auto target_shape = static_cast<ShapeKind>(target_idx);
    const int target_count = 3 + static_cast<int>(random_below(2)); // 3 或 4 张目标图

    std::array<int, 9> order = {0, 1, 2, 3, 4, 5, 6, 7, 8};
    for (unsigned remaining = static_cast<unsigned>(order.size()); remaining > 1; --remaining) {
        std::swap(order[remaining - 1], order[random_below(remaining)]);
    }

    std::array<ShapeKind, 9> grid{};
    uint16_t mask = 0;
    for (int i = 0; i < 9; ++i) {
        int slot = order[static_cast<size_t>(i)];
        if (i < target_count) {
            grid[static_cast<size_t>(slot)] = target_shape;
            mask |= static_cast<uint16_t>(1u << slot);
        } else {
            int decoy = static_cast<int>(random_below(static_cast<unsigned>(ShapeKind::Count) - 1));
            if (decoy >= target_idx) ++decoy;
            grid[static_cast<size_t>(slot)] = static_cast<ShapeKind>(decoy);
        }
    }

    CaptchaPayload payload;
    payload.challenge_id = crypto::random_hex(16);
    payload.target_label = shape_name_zh(target_shape);
    payload.prompt = "请选择所有包含「" + payload.target_label + "」的图片";
    payload.pow_salt = crypto::random_hex(8);
    payload.pow_bits = 12;
    payload.min_ms = 700;
    payload.tiles_data_uri.reserve(9);
    std::random_device rd;
    std::seed_seq seed{rd(), rd(), rd(), rd()};
    std::mt19937 rng(seed);
    for (int i = 0; i < 9; ++i) {
        payload.tiles_data_uri.push_back(render_captcha_tile_uri(grid[static_cast<size_t>(i)], rng));
    }

    const int64_t t = now_ms();
    std::lock_guard lk(mtx_);
    evict_if_full(pending_, 4096, t, [](const auto& entry) { return entry.expires_ms; });
    pending_[payload.challenge_id] = PendingChallenge{
        user_id, mask, payload.pow_salt, payload.pow_bits, t, t + 120000, 3
    };
    return payload;
}

CaptchaVerifyResult HumanCaptchaManager::verify(const std::string& user_id,
                                                const std::string& client_ip,
                                                const std::string& challenge_id,
                                                const std::vector<int>& selected_indices,
                                                const std::string& pow_nonce) {
    (void)client_ip;
    const int64_t t = now_ms();
    std::lock_guard lk(mtx_);
    auto it = pending_.find(challenge_id);
    if (it == pending_.end() || it->second.expires_ms <= t) {
        if (it != pending_.end()) pending_.erase(it);
        return {false, true, "验证已过期，请刷新题目重试"};
    }
    auto& ch = it->second;
    // 移动端 4G/5G 双栈（IPv4/IPv6）与 CGNAT 出口切换常见，题目已绑定认证 user_id 与 128-bit challenge_id + PoW，不再按精确 IP 拒判
    if (ch.user_id != user_id) {
        return {false, true, "验证会话不匹配，请重新获取题目"};
    }
    if (t - ch.created_ms < 700) {
        return {false, true, "操作过快，请人工核对后再点击验证"};
    }
    if (!verify_pow_hex(ch.pow_salt, pow_nonce, ch.pow_bits)) {
        return {false, true, "安全算力校验未通过，请刷新重试"};
    }

    uint16_t got_mask = 0;
    for (int idx : selected_indices) {
        if (idx < 0 || idx >= 9) return {false, true, "选项参数无效"};
        got_mask |= static_cast<uint16_t>(1u << idx);
    }
    if (got_mask == ch.correct_mask) {
        pending_.erase(it);
        return {true, false, ""};
    }
    --ch.tries_left;
    if (ch.tries_left <= 0) {
        pending_.erase(it);
        return {false, true, "连续多次选择不正确，已为您更换新题目"};
    }
    return {false, true, "图片选择不完全正确，请重新核对"};
}

bool SlidingRateLimiter::allow(const std::string& key, int max_requests, int window_sec, int& retry_after_sec) {
    constexpr size_t cap = 16384;
    const int64_t now = now_sec();
    std::lock_guard lk(mtx_);
    if (buckets_.size() >= cap && !buckets_.contains(key)) {
        const int64_t expired_before = now - 3600;
        evict_if_full(buckets_, cap, expired_before, [&](const auto& bucket) {
            return bucket.empty() ? expired_before : bucket.back();
        });
    }
    auto& q = buckets_[key];
    while (!q.empty() && q.front() <= now - window_sec) q.pop_front();
    if (static_cast<int>(q.size()) >= max_requests) {
        retry_after_sec = static_cast<int>(std::max<int64_t>(1, (q.front() + window_sec) - now));
        return false;
    }
    q.push_back(now);
    retry_after_sec = 0;
    return true;
}

EmailCheckResult validate_and_normalize_email(const std::string& raw) {
    EmailCheckResult res;
    std::string s = sakura::util::to_lower_ascii(sakura::util::trim(raw));
    if (s.empty() || s.size() > 120) {
        res.error = "请输入有效的邮箱地址";
        return res;
    }
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7F) {
            res.error = "邮箱格式不正确，不能包含空格或特殊控制字符";
            return res;
        }
    }
    auto at = s.find('@');
    if (at == std::string::npos || at == 0 || at + 1 >= s.size() || s.find('@', at + 1) != std::string::npos) {
        res.error = "请输入有效的邮箱地址";
        return res;
    }
    std::string local = s.substr(0, at);
    std::string domain = s.substr(at + 1);
    if (local.size() > 64 || local.front() == '.' || local.back() == '.' || local.find("..") != std::string::npos) {
        res.error = "邮箱用户名部分格式不正确";
        return res;
    }
    if (local.find('+') != std::string::npos) {
        res.error = "暂不支持带 + 别名的邮箱，请使用主邮箱地址";
        return res;
    }
    for (char c : local) {
        bool okc = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!okc) {
            res.error = "邮箱用户名包含不支持的字符";
            return res;
        }
    }

    std::string norm_local = local;
    std::string norm_domain = domain;
    if (domain == "qq.com" || domain == "foxmail.com") {
        res.provider = "QQ 邮箱";
    } else if (domain == "163.com" || domain == "126.com" || domain == "yeah.net") {
        res.provider = "网易邮箱";
    } else if (domain == "gmail.com" || domain == "googlemail.com") {
        res.provider = "Google 邮箱";
        norm_domain = "gmail.com";
        norm_local.erase(std::remove(norm_local.begin(), norm_local.end(), '.'), norm_local.end());
    } else if (domain == "outlook.com" || domain == "hotmail.com" || domain == "live.com" || domain == "msn.com") {
        res.provider = "微软 Outlook";
    } else {
        res.error = "仅支持 QQ 邮箱（@qq.com/@foxmail.com）、网易邮箱（@163.com/@126.com/@yeah.net）、Google 邮箱（@gmail.com）及微软邮箱（@outlook.com/@hotmail.com/@live.com/@msn.com）";
        return res;
    }

    if (norm_local.empty()) {
        res.error = "邮箱用户名格式无效";
        return res;
    }
    res.ok = true;
    res.display_email = local + "@" + domain;
    res.normalized_email = norm_local + "@" + norm_domain;
    return res;
}

EmailChallengeInfo EmailVerifyManager::start_challenge(const std::string& normalized_email,
                                                       const std::string& display_email,
                                                       const std::string& purpose,
                                                       const std::string& /*client_ip*/,
                                                       const std::string& verify_address) {
    EmailChallengeInfo info;
    constexpr int64_t cooldown_ms = 20000;
    const int64_t t = now_ms();
    const std::string cool_key = purpose + "|" + normalized_email;

    std::lock_guard lk(mtx_);
    auto cit = last_start_ms_.find(cool_key);
    if (cit != last_start_ms_.end() && (t - cit->second) < cooldown_ms) {
        info.error = "获取验证指令过于频繁，请稍候再试";
        info.retry_after_sec = static_cast<int>((cooldown_ms - (t - cit->second) + 999) / 1000);
        return info;
    }

    // 使用无歧义字符集生成 6 位随机校验码（排除 0/O/1/I/L）
    static constexpr char kAlpha[] = "23456789ABCDEFGHJKMNPQRSTUVWXYZ";
    std::string code = "SAKURA-";
    for (int i = 0; i < 6; ++i) code.push_back(kAlpha[random_below(sizeof(kAlpha) - 1)]);

    const std::string cid = crypto::random_hex(16);
    evict_if_full(pending_, 4096, t, [](const auto& entry) { return entry.expires_ms; });
    evict_if_full(last_start_ms_, 8192, t - cooldown_ms, [](int64_t started_ms) { return started_ms; });
    pending_[cid] = PendingEmailChallenge{
        cid, normalized_email, display_email, purpose, code, t, t + 600000, false, false
    };
    last_start_ms_[cool_key] = t;

    info.ok = true;
    info.challenge_id = cid;
    info.code = code;
    info.verify_address = verify_address;
    info.display_email = display_email;
    info.normalized_email = normalized_email;
    info.purpose = purpose;
    info.expires_in_sec = 600;
    return info;
}

bool EmailVerifyManager::confirm_webhook(const std::string& raw_from_email,
                                         const std::string& raw_code,
                                         bool auth_passed) {
    if (!auth_passed) return false;
    auto chk = validate_and_normalize_email(raw_from_email);
    if (!chk.ok) return false;
    std::string code = sakura::util::to_upper_ascii(sakura::util::trim(raw_code));
    if (code.size() < 8 || code.size() > 32) return false;

    const int64_t t = now_ms();
    std::lock_guard lk(mtx_);
    bool matched = false;
    for (auto& [_, ch] : pending_) {
        if (ch.consumed || ch.expires_ms <= t) continue;
        if (ch.normalized_email == chk.normalized_email && ch.code == code) {
            ch.verified = true;
            matched = true;
        }
    }
    return matched;
}

EmailChallengeStatus EmailVerifyManager::status(const std::string& challenge_id) {
    EmailChallengeStatus st;
    const int64_t t = now_ms();
    std::lock_guard lk(mtx_);
    auto it = pending_.find(challenge_id);
    if (it == pending_.end()) return st;
    const auto& ch = it->second;
    st.found = true;
    st.verified = ch.verified;
    st.expired = ch.expires_ms <= t;
    st.consumed = ch.consumed;
    st.display_email = ch.display_email;
    st.purpose = ch.purpose;
    return st;
}

bool EmailVerifyManager::consume_verified(const std::string& challenge_id,
                                          const std::string& expected_normalized_email,
                                          const std::string& expected_purpose,
                                          std::string& out_error) {
    const int64_t t = now_ms();
    std::lock_guard lk(mtx_);
    auto it = pending_.find(challenge_id);
    if (it == pending_.end()) {
        out_error = "验证会话不存在或已过期，请重新获取验证指令";
        return false;
    }
    auto& ch = it->second;
    if (ch.expires_ms <= t) {
        pending_.erase(it);
        out_error = "验证指令已过期，请重新获取";
        return false;
    }
    if (ch.consumed) {
        out_error = "该验证指令已被使用，请重新获取";
        return false;
    }
    if (ch.purpose != expected_purpose || ch.normalized_email != expected_normalized_email) {
        out_error = "验证邮箱或用途与当前操作不匹配";
        return false;
    }
    if (!ch.verified) {
        out_error = "尚未收到你的验证邮件，请用填写的邮箱向验证地址发送包含验证码的邮件";
        return false;
    }
    ch.consumed = true;
    return true;
}

} // namespace sakura::sec
