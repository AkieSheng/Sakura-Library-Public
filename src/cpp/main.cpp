#include "crypto.hpp"
#include "handlers.hpp"
#include "http_server.hpp"
#include "image_ops.hpp"
#include "paths.hpp"
#include "store.hpp"

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {

// 仅在进程入口持有 data/.server.lock，不放入 Store::init()，以便 store-compat 离线测试重叠构造多个 Store 实例。
class DataDirLock {
public:
    bool acquire(const fs::path& data_dir) {
        std::error_code ec;
        fs::create_directories(data_dir, ec);
        if (ec) return false;
        const fs::path lock_path = data_dir / ".server.lock";
#ifdef _WIN32
        handle_ = CreateFileW(lock_path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        const std::string pid = std::to_string(GetCurrentProcessId()) + "\n";
        DWORD written = 0;
        SetFilePointer(handle_, 0, nullptr, FILE_BEGIN);
        SetEndOfFile(handle_);
        WriteFile(handle_, pid.data(), static_cast<DWORD>(pid.size()), &written, nullptr);
        return true;
#else
        fd_ = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
        if (fd_ < 0) return false;
        if (::flock(fd_, LOCK_EX | LOCK_NB) != 0) {
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        const std::string pid = std::to_string(::getpid()) + "\n";
        if (::ftruncate(fd_, 0) == 0) {
            const auto ignored = ::write(fd_, pid.data(), pid.size());
            (void)ignored;
        }
        return true;
#endif
    }

    ~DataDirLock() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::flock(fd_, LOCK_UN);
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    DataDirLock() = default;
    DataDirLock(const DataDirLock&) = delete;
    DataDirLock& operator=(const DataDirLock&) = delete;

private:
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    int fd_ = -1;
#endif
};

} // namespace

static sakura::http::Server* g_server = nullptr;

static void on_signal(int) {
    if (g_server) g_server->stop();
}

static std::string env_or(const char* name, const std::string& def) {
    const char* v = std::getenv(name);
    return (v && *v) ? std::string(v) : def;
}

int main(int argc, char** argv) try {
    std::string host = env_or("SAKURA_HOST", "127.0.0.1");
    int port = std::stoi(env_or("SAKURA_PORT", "8391"));
    fs::path root = sakura::path_from_utf8(env_or("SAKURA_ROOT", "/srv/sakura"));
    fs::path web_root = sakura::path_from_utf8(env_or("SAKURA_WEB_ROOT", ""));
    bool geo_block = env_or("SAKURA_GEO_BLOCK", "1") != "0";
    bool require_cf = env_or("SAKURA_REQUIRE_CF", "0") == "1";
    std::string origin_secret = env_or("SAKURA_ORIGIN_SECRET", "");

    bool index_only = false;
    bool prewarm_thumbs = false;
    std::string opt_mode; // "" / "dry-run" / "apply"
    std::string opt_format = "webp";
    std::string opt_out_dir;
    std::string opt_thumbs_dir;
    int opt_quality = 88;
    int opt_limit = 0;
    for (int i = 1; i + 1 < argc; i += 2) {
        std::string k = argv[i];
        std::string v = argv[i + 1];
        if (k == "--index-only") index_only = v == "true";
        else if (k == "--prewarm-thumbs") prewarm_thumbs = v == "true";
        else if (k == "--optimize-storage") opt_mode = v;
        else if (k == "--opt-format") opt_format = v;
        else if (k == "--opt-out-dir") opt_out_dir = v;
        else if (k == "--opt-thumbs-dir") opt_thumbs_dir = v;
        else if (k == "--opt-quality") opt_quality = std::clamp(std::stoi(v), 75, 95);
        else if (k == "--opt-limit") opt_limit = std::max(0, std::stoi(v));
        else if (k == "--host") host = v;
        else if (k == "--port") port = std::stoi(v);
        else if (k == "--root") root = sakura::path_from_utf8(v);
        else if (k == "--web-root") web_root = sakura::path_from_utf8(v);
    }

    if (web_root.empty()) web_root = root / "dist" / "wwwroot";
    sakura::core::Paths paths;
    paths.root = root;
    paths.source_root = root / "source-graph";
    paths.data_dir = root / "data";
    paths.thumbs_dir = root / "thumbs";
    paths.web_root = web_root;
    paths.trash_dir = paths.data_dir / "trash";
    paths.bg_dir = paths.data_dir / "backgrounds";
    paths.review_uploads_dir = paths.data_dir / "pending";

    if (!opt_mode.empty()) {
        const bool dry_run = (opt_mode != "apply");
        const bool to_webp = (opt_format != "same");
        const bool staged = !dry_run && !opt_out_dir.empty();
        const fs::path out_root = staged ? sakura::path_from_utf8(opt_out_dir) : fs::path{};

        std::vector<fs::path> files;
        for (auto it = fs::recursive_directory_iterator(paths.source_root);
             it != fs::recursive_directory_iterator(); ++it) {
            if (!it->is_regular_file()) continue;
            auto p = sakura::utf8_path(it->path());
            if (staged || sakura::img::is_supported_image_ext(p)) files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        if (opt_limit > 0 && static_cast<int>(files.size()) > opt_limit) {
            std::vector<fs::path> sampled;
            sampled.reserve(static_cast<size_t>(opt_limit));
            for (int i = 0; i < opt_limit; ++i) {
                size_t idx = static_cast<size_t>(static_cast<double>(i) * files.size() / opt_limit);
                sampled.push_back(files[std::min(idx, files.size() - 1)]);
            }
            files = std::move(sampled);
        }
        int64_t total_before = 0, total_after = 0;
        int processed = 0, checked = 0, optimized = 0;
        for (const auto& f : files) {
            ++processed;
            std::error_code ec;
            const auto rel = f.lexically_relative(paths.source_root);
            const fs::path target_dir = staged ? (out_root / rel.parent_path()) : fs::path{};
            if (staged) fs::create_directories(target_dir, ec);

            bool wrote_opt = false;
            if (sakura::img::is_supported_image_ext(sakura::utf8_path(f))) {
                auto r = sakura::img::optimize_storage_image(
                    sakura::utf8_path(f), opt_quality, to_webp, 15, dry_run,
                    staged ? sakura::utf8_path(target_dir) : "");
                if (r.supported) {
                    ++checked;
                    total_before += r.before_bytes;
                    total_after += r.after_bytes;
                    if (r.would_save) ++optimized;
                    wrote_opt = r.applied;
                }
            }
            if (staged && !wrote_opt) {
                const fs::path dst = target_dir / f.filename();
                if (!fs::exists(dst, ec)) {
                    fs::create_hard_link(f, dst, ec);
                    if (ec) fs::copy_file(f, dst, ec);
                }
            }
            // 同步为新产物预热 320.webp + 240.webp，保证原子切换后零冷缓存回退
            if (staged && !opt_thumbs_dir.empty()) {
                fs::path final_file = target_dir / f.filename();
                if (wrote_opt) {
                    fs::path wp = final_file;
                    wp.replace_extension(".webp");
                    if (fs::exists(wp, ec)) final_file = wp;
                }
                if (sakura::img::is_supported_image_ext(sakura::utf8_path(final_file))) {
                    auto new_id = sakura::crypto::sha256_file_prefix16_hex(sakura::utf8_path(final_file));
                    if (!new_id.empty()) {
                        fs::path tdir = sakura::path_from_utf8(opt_thumbs_dir) / new_id;
                        sakura::img::prewarm_webp_pair(sakura::utf8_path(final_file),
                                                       sakura::utf8_path(tdir / "320.webp"),
                                                       sakura::utf8_path(tdir / "240.webp"));
                    }
                }
            }
            if (processed % 250 == 0 || processed == static_cast<int>(files.size())) {
                double pct = total_before > 0 ? (100.0 * (total_before - total_after) / total_before) : 0.0;
                std::cout << "[sakura-opt] progress " << processed << "/" << files.size()
                          << " saved_files=" << optimized
                          << " before_mb=" << std::fixed << std::setprecision(1) << (total_before / 1048576.0)
                          << " after_mb=" << (total_after / 1048576.0)
                          << " saving=" << pct << "%\n" << std::flush;
            }
        }
        double pct = total_before > 0 ? (100.0 * (total_before - total_after) / total_before) : 0.0;
        std::cout << "[sakura-opt] DONE mode=" << (dry_run ? "dry-run" : "apply")
                  << " format=" << (to_webp ? "webp" : "same")
                  << " quality=" << opt_quality
                  << " checked=" << checked
                  << " saved_files=" << optimized
                  << " before_mb=" << std::fixed << std::setprecision(2) << (total_before / 1048576.0)
                  << " after_mb=" << (total_after / 1048576.0)
                  << " saving_pct=" << std::setprecision(1) << pct << "%\n" << std::flush;
        if (!dry_run && !staged && optimized > 0) {
            DataDirLock data_lock;
            if (!data_lock.acquire(paths.data_dir)) {
                std::cerr << "[sakura] 无法获取数据目录独占锁 data/.server.lock，可能已有另一个实例正在运行\n";
                return 1;
            }
            sakura::core::Store store(paths);
            store.init();
            auto scan = store.reindex(true);
            std::cout << "[sakura-opt] Reindexed " << scan.total << " images in " << scan.seconds << "s\n";
        }
        return 0;
    }

    if (prewarm_thumbs) {
        DataDirLock data_lock;
        if (!data_lock.acquire(paths.data_dir)) {
            std::cerr << "[sakura] 无法获取数据目录独占锁 data/.server.lock，可能已有另一个实例正在运行\n";
            return 1;
        }
        sakura::core::Store store(paths);
        store.init();
        store.reindex(false);
        std::vector<std::pair<std::string, std::string>> todo;
        {
            std::shared_lock lk(store.mutex());
            todo.reserve(store.images_.size());
            for (const auto& im : store.images_) {
                todo.emplace_back(im.id, im.path);
            }
        }
        int done = 0, generated = 0, skipped = 0;
        for (const auto& [id, rel] : todo) {
            ++done;
            fs::path tdir = paths.thumbs_dir / id;
            fs::path p320 = tdir / "320.webp";
            fs::path p240 = tdir / "240.webp";
            std::error_code ec;
            bool has320 = fs::exists(p320, ec) && fs::file_size(p320, ec) > 0;
            bool has240 = fs::exists(p240, ec) && fs::file_size(p240, ec) > 0;
            if (has320 && has240) {
                ++skipped;
            } else {
                fs::path src = paths.source_root / sakura::path_from_utf8(rel);
                if (sakura::img::prewarm_webp_pair(sakura::utf8_path(src), sakura::utf8_path(p320), sakura::utf8_path(p240))) {
                    ++generated;
                }
            }
            if (done % 500 == 0 || done == static_cast<int>(todo.size())) {
                std::cout << "[sakura-prewarm] " << done << "/" << todo.size()
                          << " generated=" << generated << " skipped=" << skipped << "\n" << std::flush;
            }
        }
        return 0;
    }

    DataDirLock data_lock;
    if (!data_lock.acquire(paths.data_dir)) {
        std::cerr << "[sakura] 无法获取数据目录独占锁 data/.server.lock，可能已有另一个实例正在运行\n";
        return 1;
    }

    sakura::core::Store store(paths);
    store.init();
    auto scan = store.reindex(index_only);
    std::cout << "[sakura-cpp] Indexed " << scan.total << " images in " << scan.seconds << "s\n";

    if (index_only) return 0;
    if (require_cf && !sakura::http::is_loopback_ip_strict(host) && origin_secret.empty()) {
        std::cerr << "[sakura] 警告：已启用 SAKURA_REQUIRE_CF=1 且绑定非回环地址，但未设置 SAKURA_ORIGIN_SECRET；建议配置共享源站密钥头防直连伪造 CF-Ray\n";
    }
    sakura::api::Router router(store);
    sakura::http::Server server(host, port);
    server.set_geo_block_cn_hk_mo_tw(geo_block);
    server.set_require_cloudflare(require_cf);
    server.set_origin_secret(std::move(origin_secret));
    server.set_handler([&](const sakura::http::Request& req, sakura::http::Response& resp) {
        router.dispatch(req, resp);
    });

    g_server = &server;
    const struct ResetServer {
        ~ResetServer() { g_server = nullptr; }
    } reset_server;
    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif

    std::cout << "[sakura-cpp] Listening on http://" << host << ":" << port
              << " (geo_block=" << (geo_block ? "ON" : "OFF")
              << ", require_cf=" << (require_cf ? "ON" : "OFF") << ")\n"
              << std::flush;

    if (!server.start()) {
        std::cerr << "[sakura-cpp] Failed to bind " << host << ":" << port << "\n";
        return 1;
    }
    return 0;
} catch (const std::exception& e) {
    std::cerr << "Startup failed: " << e.what() << '\n';
    return 1;
}
