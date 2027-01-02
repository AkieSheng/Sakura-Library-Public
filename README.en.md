# 桜色図書館 · Sakura Library

![Version](https://img.shields.io/badge/version-v1.7.0-b8326a?style=flat-square) ![Backend](https://img.shields.io/badge/backend-C%2B%2B20-00599C?style=flat-square) ![Frontend](https://img.shields.io/badge/frontend-Zero--Build%20HTML%2FCSS%2FJS-f7df1e?style=flat-square) ![Design](https://img.shields.io/badge/design-Material%20Design%203-6750a4?style=flat-square) ![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows-2ea44f?style=flat-square) ![Live Demo](https://img.shields.io/badge/demo-akie.dpdns.org-1a73e8?style=flat-square)

A lightweight, self-hosted anime illustration gallery for individuals and small teams. Drop your image folders into `source-graph/` and get a private gallery with browsing, bilingual tag search, favorites, user submissions, and content category controls out of the box.

[简体中文](README.md) | English | Live Demo: [https://akie.dpdns.org](https://akie.dpdns.org) | [Screenshots](#screenshots) | [Features](#features) | [Quick Start](#quick-start) | [Configuration](#configuration)

![Home random artwork view (light mode)](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-home-light.png)

## Screenshots

| Gallery Filter Drawer (Light Mode) | Gallery Grid (Dark Mode) |
| --- | --- |
| ![Gallery filter drawer in light mode](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-gallery-light.png) | ![Gallery grid in dark mode](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-gallery-dark.png) |

| Fullscreen Immersive Lightbox | Responsive Mobile Home |
| --- | --- |
| ![Fullscreen immersive lightbox](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-lightbox.png) | <img src="https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-mobile.png" alt="Responsive mobile home" width="240"> |

## Features

- **Visual Experience**: Material Design 3 frosted-glass UI with light/dark modes, 4 dynamic color themes, instant Chinese/English switching, real byte-level loading ring on the homepage, and an ambient-blur fullscreen lightbox.
- **Faceted Search & Series Mode**: Subfolder names inside `source-graph/` become tags by default (with configurable `noTagFolders` and `implies` rules), paired with persistent Tags/Folders switching, live faceted counts, orientation/resolution/`AND/OR` filters, and continuous series reading (`seriesFolders`).
- **Community, Governance & Health Checks**: Supports All Ages, R18, AI, and Coser categories (R18 and Coser unlock via daily rotating invite codes), favorites, history, user submissions, moderation workflow, multi-work indexing (`extraFolders`), one-click archiving, Tier -1 local AI detection, reverse-lookup workbench, and 64-bit dHash deduplication.
- **Zero-Bloat Architecture & Layered Security**: Single-binary C++20 server (no web framework or database server) + zero-build vanilla frontend with multi-width WebP/JPEG thumbnails, admin asset isolation and search-engine concealment, optional site/folder password locks, session-bound signed URLs and anti-scraping quotas, optional AES-256-GCM + WebCrypto in-memory decryption, at-rest `enc:v1` field encryption, lossless metadata stripping for served restricted originals, and local trace clearing / incognito browsing.

## Quick Start

### Debian / Linux

Install build dependencies, compile, and run:

```bash
sudo apt update
sudo apt install -y g++ make libssl-dev libjpeg-dev libpng-dev libwebp-dev libgif-dev nlohmann-json3-dev
make -C src/cpp -j"$(nproc)"
mkdir -p source-graph
./src/cpp/sakura-server --root "$PWD" --web-root "$PWD/src/web"
```

### Windows (MSYS2 MinGW64)

Install `gcc`, `make`, `openssl`, `libjpeg-turbo`, `libpng`, `libwebp`, `giflib`, and `nlohmann-json` in MSYS2 MinGW64, then build and run:

```bash
make -C src/cpp -j"$(nproc)"
mkdir -p source-graph
./src/cpp/sakura-server.exe --root "$PWD" --web-root "$PWD/src/web"
```

Place your artwork folders inside `source-graph/` and open `http://127.0.0.1:8391`. On first boot, a random admin password is written to `initialPassword` in `data/admin.json`—change it immediately after signing in.

## Configuration

Site branding, announcements, pagination, and folder visibility can be updated live in the admin panel. CLI flags (`--host`, `--port`, `--root`, `--web-root`) take precedence over environment variables:

| Variable | Default | Description |
| --- | --- | --- |
| `SAKURA_HOST` | `127.0.0.1` | Bind address (set to `0.0.0.0` for LAN access) |
| `SAKURA_PORT` | `8391` | Listening port |
| `SAKURA_ROOT` | `/srv/sakura` (or `--root`) | Runtime root containing `source-graph/`, `data/`, `thumbs/`, `logs/` |
| `SAKURA_WEB_ROOT` | Auto-detected `src/web` | Static frontend directory; edits take effect on refresh |
| `SAKURA_REQUIRE_CF` | `0` | Set to `1` to require proxy headers and block direct origin bypass |
| `SAKURA_DATA_KEY` | Empty | Optional 64-char hex master key for at-rest field encryption (overrides key file) |
| `SAKURA_DATA_KEY_FILE` | Empty | Optional path to at-rest master key file; defaults to `data/.data-master.key` (`0600`) |
| `SAKURA_STORAGE_OPTIMIZE` | `0` | Set to `1` to optimize newly imported originals into full-resolution WebP |

**Runtime Directories & Backup**

- `source-graph/`: Original artwork folders (folder names become tags)
- `data/`: Index, users, settings, and trash — **back up this directory only**
- `thumbs/` & `logs/`: Thumbnail cache and runtime logs (safe to clear and rebuild)

**Public Exposure**

The server binds to `127.0.0.1:8391` by default. When publishing behind a reverse proxy or Cloudflare Tunnel, restrict `/api/admin/*` via reverse proxy rules, Cloudflare Access, or SSH port forwarding (`ssh -L 8391:127.0.0.1:8391 user@host`).

## License

- Copyright for all artwork belongs to the respective creators. Deployers are responsible for public visibility and content compliance.
