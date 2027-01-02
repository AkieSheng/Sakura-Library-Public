# 桜色図書館 · Sakura Library

![Version](https://img.shields.io/badge/version-v1.7.0-b8326a?style=flat-square) ![Backend](https://img.shields.io/badge/backend-C%2B%2B20-00599C?style=flat-square) ![Frontend](https://img.shields.io/badge/frontend-Zero--Build%20HTML%2FCSS%2FJS-f7df1e?style=flat-square) ![Design](https://img.shields.io/badge/design-Material%20Design%203-6750a4?style=flat-square) ![Platform](https://img.shields.io/badge/platform-Linux%20%7C%20Windows-2ea44f?style=flat-square) ![Live Demo](https://img.shields.io/badge/demo-akie.dpdns.org-1a73e8?style=flat-square)

面向个人或小团队的自托管日系插画图库。将图片文件夹放入 `source-graph/` 即可开箱获得可浏览、可检索、可收藏、支持投稿审核与内容分级控制的私人图库站点。

简体中文 | [English](README.en.md) | 在线演示：[https://akie.dpdns.org](https://akie.dpdns.org) | [界面预览](#界面预览) | [核心特性](#核心特性) | [快速开始](#快速开始) | [配置说明](#配置说明)

![首页随机邂逅（浅色模式）](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-home-light.png)

## 界面预览

| 图库筛选抽屉（浅色模式） | 图库网格视图（深色模式） |
| --- | --- |
| ![图库筛选抽屉（浅色模式）](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-gallery-light.png) | ![图库网格视图（深色模式）](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-gallery-dark.png) |

| 全屏沉浸式灯箱 | 移动端自适应首页 |
| --- | --- |
| ![全屏沉浸式灯箱](https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-lightbox.png) | <img src="https://raw.githubusercontent.com/AkieSheng/Sakura-Library-Public/assets/preview-mobile.png" alt="移动端自适应首页" width="240"> |

## 核心特性

- **视觉与交互**：Material Design 3 磨砂玻璃界面，支持浅色/深色模式、4 套动态主题色与中英双语即时切换；首页原图展示配真实加载进度环与每日推荐条，灯箱支持主色氛围模糊背景、键盘翻页与手势缩放。
- **双语深度检索与合集阅读**：`source-graph/` 下的子目录名默认自动成为标签（支持配置 `noTagFolders` 不派生标签目录与 `implies` 蕴含规则），提供「标签 / 目录」双模式、分面实时计数、画幅/分辨率/`AND/OR` 筛选与合集连续阅读模式（`seriesFolders`）。
- **社区、治理与体检去重**：支持全年龄、R18、AI、Coser 内容分级（R18 / Coser 需每日轮换邀请码解锁），涵盖用户收藏、历史、投稿与审核流；管理面板支持多作品索引（`extraFolders`）、一键按作品归档、目录合并、Tier -1 本地 AI 探测、联网溯源工作台与 64-bit dHash 感知哈希去重。
- **轻量高性能架构与多层安全**：单文件原生 C++20 服务端（无 Web 框架与外部数据库依赖）+ 零构建原生前端，内置多档宽度 WebP / JPEG 缩略图管线、前后台管理资产隔离与防爬虫收录、可选整站与目录独立口令锁、受限图会话签名与配额熔断、可选 AES-256-GCM + WebCrypto 内存解密、`data/` 敏感字段静态加密、对外受限原图无损元数据剥离以及本地一键清痕/无痕浏览。

## 快速开始

### Debian / Linux

安装编译依赖后构建并启动：

```bash
sudo apt update
sudo apt install -y g++ make libssl-dev libjpeg-dev libpng-dev libwebp-dev libgif-dev nlohmann-json3-dev
make -C src/cpp -j"$(nproc)"
mkdir -p source-graph
./src/cpp/sakura-server --root "$PWD" --web-root "$PWD/src/web"
```

### Windows (MSYS2 MinGW64)

在 MSYS2 MinGW64 中安装 `gcc`、`make`、`openssl`、`libjpeg-turbo`、`libpng`、`libwebp`、`giflib`、`nlohmann-json` 后构建运行：

```bash
make -C src/cpp -j"$(nproc)"
mkdir -p source-graph
./src/cpp/sakura-server.exe --root "$PWD" --web-root "$PWD/src/web"
```

将图片按文件夹放入 `source-graph/`，浏览器打开 `http://127.0.0.1:8391` 即可访问。首次启动会在 `data/admin.json` 的 `initialPassword` 字段生成随机管理员口令，登录后请立即修改。

## 配置说明

常规站点外观、公告、分页与收录范围均可直接在管理面板中热修改；启动参数（`--host`、`--port`、`--root`、`--web-root`）优先级高于以下常用环境变量：

| 环境变量 | 默认值 | 说明 |
| --- | --- | --- |
| `SAKURA_HOST` | `127.0.0.1` | 监听地址；局域网访问设为 `0.0.0.0` |
| `SAKURA_PORT` | `8391` | 监听端口 |
| `SAKURA_ROOT` | `/srv/sakura`（或 `--root`） | 运行根目录，存放 `source-graph/`、`data/`、`thumbs/`、`logs/` |
| `SAKURA_WEB_ROOT` | 自动定位 `src/web` | 前端静态资源目录，修改后刷新浏览器即生效 |
| `SAKURA_REQUIRE_CF` | `0` | 设为 `1` 时要求代理透传头，防止绕过反向代理/CDN 直连源站 |
| `SAKURA_DATA_KEY` | 空 | 可选 64 位十六进制静态加密主密钥（优先级高于密钥文件） |
| `SAKURA_DATA_KEY_FILE` | 空 | 可选静态加密主密钥文件路径；均未配置时自动使用 `data/.data-master.key`（`0600`） |
| `SAKURA_STORAGE_OPTIMIZE` | `0` | 设为 `1` 时对新入库原图执行保留原分辨率的高质量 WebP 压缩 |

**运行目录与备份**

- `source-graph/`：原图目录（子目录名即标签）
- `data/`：索引、用户、设置与回收站，**日常备份只需保留此目录**
- `thumbs/` / `logs/`：缩略图缓存与运行日志，可随时清理重建

**公网访问建议**

默认仅监听 `127.0.0.1:8391`。通过反向代理或 Cloudflare Tunnel 暴露公网时，请务必对 `/api/admin/*` 配置访问限制（如反向代理白名单、Cloudflare Access 或 SSH 端口转发 `ssh -L 8391:127.0.0.1:8391 user@host`）。

## 许可

- 站内所有图片作品版权均归原作者所有；本项目仅提供自托管图库程序，部署者需自行对公开范围与内容合规负责。
