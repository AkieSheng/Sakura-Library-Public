# 桜色図書館 · Sakura Library

![Version](https://img.shields.io/badge/version-v1.4-b8326a?style=flat-square) ![Backend](https://img.shields.io/badge/backend-C%2B%2B20-00599C?style=flat-square) ![Frontend](https://img.shields.io/badge/frontend-Zero--Build%20HTML%2FCSS%2FJS-f7df1e?style=flat-square) ![Design](https://img.shields.io/badge/design-Material%20Design%203-6750a4?style=flat-square) ![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux-2ea44f?style=flat-square) ![Live Demo](https://img.shields.io/badge/demo-akie.dpdns.org-1a73e8?style=flat-square)

A self-hosted anime illustration gallery for individuals and small teams. Drop your image folders into `source-graph/` and get a private gallery with browsing, search, favorites, user submissions, moderation workflows, and content category controls out of the box.

[简体中文](README.md) | English | Live Demo: [https://akie.dpdns.org](https://akie.dpdns.org) | [Screenshots](#screenshots) | [Features](#features) | [Quick Start](#quick-start) | [Documentation](#documentation)

![Home random artwork view (light mode)](docs/assets/preview-home-light.png)

## Screenshots

| Gallery Filter Drawer (Light Mode) | Gallery Grid (Dark Mode) |
| --- | --- |
| ![Gallery filter drawer in light mode](docs/assets/preview-gallery-light.png) | ![Gallery grid in dark mode](docs/assets/preview-gallery-dark.png) |

| Fullscreen Immersive Lightbox | Responsive Mobile Home |
| --- | --- |
| ![Fullscreen immersive lightbox](docs/assets/preview-lightbox.png) | <img src="docs/assets/preview-mobile.png" alt="Responsive mobile home" width="240"> |

## Features

### Browsing & Visual Experience

- Material Design 3 Expressive frosted-glass interface with five-level light and dark surface palettes plus four dynamic color themes (Sakura, Lavender, Cobalt, and Sage).
- Built-in Chinese and English switching across the visitor view, user space, and admin panel, taking effect immediately.
- A site-wide bilingual tag dictionary supports search in both directions using Chinese names, English names, or aliases.
- Homepage displays full-resolution artwork with a real byte-level loading progress ring, supports `R` or `Space` to draw another image, and shows a daily pinned recommendation strip below the fold.
- Unified 1:1 square centered grid across the gallery, leaderboards, and community feed, supporting include tags, exclude tags, folder filters, keyword search, and multiple sort orders.
- Fullscreen immersive lightbox transitions seamlessly from a cached thumbnail to the original image over a dominant-color ambient blur, with previous/next navigation, double-click zoom, and touch swipe gestures.
- Dedicated responsive layouts for desktop and mobile with a left navigation drawer, right filter side sheet, bottom sheet on narrow screens, safe-area inset handling, and high-contrast text surfaces.

### Community & Content Moderation

- Images can belong to multiple categories: All Ages, R18, AI, and Coser. Guests can only see All Ages content. Signed-in users can freely toggle All Ages and AI, and only R18 and Coser require an invite code to unlock. When R18 is off, every image tagged R18 stays hidden, even if it also belongs to another category.
- Guests can browse the homepage, gallery, tags, folders, and leaderboards. Downloading originals, saving favorites, viewing browsing history, and submitting images require signing in. The community feed displays approved user submissions.
- Complete moderation workflow supporting image uploads, tag suggestions, removal requests, and reviewer-role applications; approved reviewers must read and acknowledge moderation rules before elevated actions activate.
- Admin panel supports single and batch tag editing, cross-folder moves with automatic tag synchronization, direct imports, soft-delete trash and recovery, folder visibility controls, site copy and background management, user ban/password reset, and index reconciliation.
- The Tags & source review workbench includes a zero-dependency online reverse image lookup engine, a persistent loopback worker, and an MCP server. It supports batch tag transactions, undo that preserves folder tags, automatic selection of multiple recommended tags, and review drafts that preserve edits.

### Performance & Architecture

- Single-binary native C++20 server using `poll` / `WSAPoll` keep-alive multiplexing and multithreaded request handling, with zero web framework or database dependencies; the same source builds on Windows and Debian 13 / Linux.
- Zero-build native frontend with no `package.json` or bundler; edits under `src/web/` take effect on refresh, and static assets are automatically versioned by modification time.
- Multi-width WebP / JPEG thumbnail pipeline with offline prewarming support and zero-downtime high-quality WebP storage optimization for existing libraries.

### Security & Edge Protection

- The server enforces authentication, hidden-image isolation, and content category visibility rules. Restricted media and auth endpoints return `no-store` cache headers for both browsers and CDNs.
- Passwords use salted PBKDF2-SHA256 hashing, session cookies are HMAC-signed and server-revocable, and admin or account-sensitive writes enforce CSRF protection.
- Optional Cloudflare Email Routing reverse email verification, in-site image CAPTCHA for datacenter or broadcast IP ranges, and regional access control.

## Tech Stack

| Layer | Stack | Notes |
| --- | --- | --- |
| Server | C++20, `OpenSSL`, `libjpeg`, `libpng`, `libwebp`, `libgif`, `nlohmann/json` | Single executable using standard distribution libraries |
| Frontend | Vanilla HTML / CSS / ES JavaScript | Zero-build, zero npm dependencies, inline SVG icons and i18n dictionaries |
| Storage | Local filesystem | Folder names become tags; atomic writes; back up `data/` only |
| Tooling | PowerShell, Bash, Node.js | Covers builds, service control, tunnels, gallery sync, and automated checks |

## Quick Start

### Windows

Place your image folders inside `source-graph/` at the repository root (each subfolder name becomes a tag), then run:

```powershell
powershell -ExecutionPolicy Bypass -File scripts\start.ps1
```

The script builds the backend, starts the server, and launches the public tunnel; pass `-LocalOnly` for LAN-only access. Open `http://127.0.0.1:8391` in your browser. The generated initial admin password is stored under `initialPassword` in `data/admin.json`; change it immediately after signing in.

### Isolated LAN Testing

While the production instance runs on port `8391`, double-click `scripts\start-lan.cmd` to launch a fully isolated test instance on port `8392`. Double-click `scripts\stop-lan.cmd` when finished.

### Debian / Linux

On Debian 13 (Debian 12 is also supported), install build dependencies, compile, and run:

```bash
sudo apt update
sudo apt install -y g++ make libssl-dev libjpeg-dev libpng-dev libwebp-dev libgif-dev nlohmann-json3-dev
make -C src/cpp -j"$(nproc)"
SAKURA_HOST=127.0.0.1 SAKURA_PORT=8391 ./src/cpp/sakura-server --root "$PWD" --web-root "$PWD/src/web"
```

See [Configuration Reference (Chinese)](docs/user/config.md) for environment variables, ports, and offline maintenance flags, and [Usage & Operations Guide (Chinese)](docs/user/usage.md) for daily operations, backups, and troubleshooting.

## Project Structure

```text
Sakura-Library/
├─ src/
│  ├─ cpp/         C++20 server source and Makefile
│  └─ web/         Frontend (HTML / CSS / JS / i18n dictionaries / static images)
├─ docs/
│  ├─ user/        User manual, configuration reference, and FAQ (in Chinese)
│  └─ assets/      README preview screenshots
├─ scripts/        Cross-platform launchers, Linux deploy, tunnels, sync, and checks
├─ source-graph/   Original artwork directory (runtime data)
├─ data/           Index, users, settings, trash, and the only directory requiring backups
├─ thumbs/         Multi-width thumbnail cache
└─ logs/           Runtime logs
```

## Documentation

| Document | Description |
| --- | --- |
| [Usage & Operations Guide](docs/user/usage.md) | Visitor, user, and admin guides, backups, logs, and start/stop maintenance (Chinese) |
| [Configuration Reference](docs/user/config.md) | Environment variables, CLI flags, ports, directories, and admin network boundaries (Chinese) |
| [FAQ](docs/user/faq.md) | Troubleshooting unreachable sites, missing images, slow loads, and accidental deletes (Chinese) |

## Public Access

The site can be exposed publicly via Cloudflare Tunnel without a public IP or open inbound ports. Before opening public access, configure access restrictions for `/api/admin/*` through a reverse proxy, Cloudflare Access, or SSH port forwarding. See [Configuration Reference (Chinese)](docs/user/config.md) for details.

## License

- Copyright for all artwork belongs to the respective creators. This project is a self-hosted gallery tool; deployers are responsible for public visibility and content compliance.
- No formal license file is included yet. All rights are reserved until one is chosen.
