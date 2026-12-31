# 桜色図書館 · Sakura Library

![Version](https://img.shields.io/badge/version-v1.4-b8326a?style=flat-square) ![Backend](https://img.shields.io/badge/backend-C%2B%2B20-00599C?style=flat-square) ![Frontend](https://img.shields.io/badge/frontend-Zero--Build%20HTML%2FCSS%2FJS-f7df1e?style=flat-square) ![Design](https://img.shields.io/badge/design-Material%20Design%203-6750a4?style=flat-square) ![Platform](https://img.shields.io/badge/platform-Windows%20%7C%20Linux-2ea44f?style=flat-square) ![Live Demo](https://img.shields.io/badge/demo-akie.dpdns.org-1a73e8?style=flat-square)

面向个人或小团队的自托管日系插画图库。将图片目录放入 `source-graph/` 即可开箱获得可浏览、可检索、可收藏、支持投稿审核与内容类别控制的私人图库站点。

简体中文 | [English](README.en.md) | 在线演示：[https://akie.dpdns.org](https://akie.dpdns.org) | [界面预览](#界面预览) | [核心特性](#核心特性) | [快速开始](#快速开始) | [使用文档](#文档)

![首页随机邂逅（浅色模式）](docs/assets/preview-home-light.png)

## 界面预览

| 图库筛选抽屉（浅色模式） | 图库网格视图（深色模式） |
| --- | --- |
| ![图库筛选抽屉（浅色模式）](docs/assets/preview-gallery-light.png) | ![图库网格视图（深色模式）](docs/assets/preview-gallery-dark.png) |

| 全屏沉浸式灯箱 | 移动端自适应首页 |
| --- | --- |
| ![全屏沉浸式灯箱](docs/assets/preview-lightbox.png) | <img src="docs/assets/preview-mobile.png" alt="移动端自适应首页" width="240"> |

## 核心特性

### 浏览与视觉体验

- Material Design 3 Expressive 磨砂玻璃界面，提供浅色与深色双套五级表面色阶以及樱花粉、薰衣草、晴空蓝、抹茶青四套动态主题色。
- 原生中英双语切换，覆盖访客端、用户端与管理面板，切换后即时生效。
- 全站采用中英双语标签词典，支持通过标签的中文名、英文名与别名双向搜索。
- 首页展示原图并呈现真实字节加载进度环，支持 `R` 或空格键换图，下方附按日固定的每日推荐条。
- 图库、排行榜与社区统一采用 1:1 正方形居中网格，支持按标签包含、排除、目录与关键词组合检索及多种排序方式。
- 全屏沉浸式灯箱采用缩略图占位后无缝切换原图，匹配图片主色调生成氛围模糊背景，支持左右翻页、双击缩放与触屏滑动。
- 桌面端与移动端分别适配左侧主导航抽屉、右侧筛选侧栏与底部上拉面板，兼容刘海屏安全区与高对比度文本显示。

### 社区与内容治理

- 全年龄、R18、AI 与 Coser 四类内容可重叠。未登录访客仅可查看全年龄内容，登录后可自由开关全年龄与 AI，仅 R18 与 Coser 需邀请码解锁。未勾选 R18 时，带 R18 标签的图片一律隐藏，即使同时属于其他类别。
- 访客可直接浏览首页随机图、图库、标签、目录与排行榜；下载原图、红心收藏、浏览历史与投稿需登录后使用。社区独立展示经审核通过的用户投稿。
- 完整的投稿审核流，支持图片投稿、标签建议、下架申请与审核权申请；获批审核权后须阅读并确认审核规范方可直接生效。
- 管理面板支持单张与批量增删标签、跨目录移动并同步标签、直接导入、软删除回收站与恢复、目录可见性控制、站点文案与背景维护、账号封禁/重置口令以及索引对账。
- 管理端「标签与溯源」工作台提供零依赖的联网以图溯源引擎、常驻回环 Worker 与 MCP 服务端，支持批量标签事务、撤销时保护目录标签、自动多选推荐标签，以及防止编辑内容回退的审阅草稿。

### 性能与工程架构

- C++20 原生单文件服务端搭配 `poll` / `WSAPoll` Keep-Alive 多路复用与多线程请求处理，无 Web 框架与数据库依赖，Windows 与 Debian 13 / Linux 共用同一套源码。
- 零构建原生前端，无 `package.json` 与打包步骤，修改 `src/web/` 文件后刷新浏览器即可生效，静态资源按文件修改时间自动附加版本参数。
- 内置多档宽度 WebP / JPEG 缩略图管线与离线预热参数，并支持零停机存量图库 WebP 高质量压缩。

### 安全与边缘防护

- 所有鉴权、隐藏图隔离与内容类别显示规则均在服务端强制执行，受限媒体与鉴权接口统一返回 `no-store` 浏览器与边缘缓存策略。
- 口令采用加盐 PBKDF2-SHA256 哈希存储，会话 Cookie 使用 HMAC 签名并支持服务端撤销；管理端与账号敏感写操作强制 CSRF 校验。
- 可选启用 Cloudflare Email Routing 反向收信邮箱验证，以及针对机房/广播 IP 的站内图像人机验证与地区访问控制。

## 技术栈

| 层 | 选型 | 说明 |
| --- | --- | --- |
| 服务端 | C++20、`OpenSSL`、`libjpeg`、`libpng`、`libwebp`、`libgif`、`nlohmann/json` | 单可执行文件，仅依赖发行版常见系统库 |
| 前端 | 原生 HTML / CSS / ES JavaScript | 零构建、零 npm 依赖，内置 SVG 图标集与双语词典 |
| 数据存储 | 本地文件系统 | 目录即标签，原子落盘，备份只需保留 `data/` |
| 运维与验收 | PowerShell、Bash、Node.js | 覆盖构建、启停、公网隧道、图库同步与自动化验收 |

## 快速开始

### Windows 快速启动

将图片文件夹放入仓库根目录的 `source-graph/`（每个子文件夹名会自动成为标签），然后执行：

```powershell
powershell -ExecutionPolicy Bypass -File scripts\start.ps1
```

脚本会构建后端、启动服务并拉起公网隧道；仅需局域网访问时加上 `-LocalOnly`。浏览器访问 `http://127.0.0.1:8391` 即可使用。首次启动生成的管理员随机口令保存在本机 `data/admin.json` 的 `initialPassword` 字段，登录后请立即修改。

### 局域网隔离测试

当正式站仍在 `8391` 运行时，双击运行 `scripts\start-lan.cmd` 可在 `8392` 启动完全隔离的测试实例，测试结束后双击 `scripts\stop-lan.cmd` 停止。

### Debian / Linux 构建与部署

在 Debian 13（Debian 12 亦可）安装编译依赖后直接构建运行：

```bash
sudo apt update
sudo apt install -y g++ make libssl-dev libjpeg-dev libpng-dev libwebp-dev libgif-dev nlohmann-json3-dev
make -C src/cpp -j"$(nproc)"
SAKURA_HOST=127.0.0.1 SAKURA_PORT=8391 ./src/cpp/sakura-server --root "$PWD" --web-root "$PWD/src/web"
```

环境变量、端口调整与离线维护命令见[配置项参考](docs/user/config.md)，日常启停、备份与故障排查见[使用与运维手册](docs/user/usage.md)。

## 目录结构

```text
Sakura-Library/
├─ src/
│  ├─ cpp/         C++20 服务端源码与 Makefile
│  └─ web/         前端（HTML / CSS / JS / 双语词典 / 静态图）
├─ docs/
│  ├─ user/        面向使用者的手册、配置参考与常见问题
│  └─ assets/      README 界面预览截图
├─ scripts/        双平台启停、Linux 部署、公网隧道、图库同步与验收脚本
├─ source-graph/   原图目录（运行期目录）
├─ data/           索引、用户、设置、回收站等唯一需要备份的运行数据
├─ thumbs/         多档宽度缩略图缓存
└─ logs/           运行日志
```

## 文档

| 文档 | 内容 |
| --- | --- |
| [使用与运维手册](docs/user/usage.md) | 访客、注册用户与站长操作指南，备份、日志与启停维护 |
| [配置项参考](docs/user/config.md) | 环境变量、启动参数、端口、目录与管理面板网络边界 |
| [常见问题](docs/user/faq.md) | 无法访问、看不到图片、加载缓慢与误删恢复办法 |

## 公网访问

站点可通过 Cloudflare Tunnel 对外发布，无需公网 IP 或开放入站端口。开放公网前请在反向代理、Cloudflare Access 或 SSH 端口转发中配置 `/api/admin/*` 访问设置，详见[配置项参考](docs/user/config.md)。

## 许可

- 图片版权归原作者所有。本项目为自托管图库工具，公开范围与内容合规由部署者自行负责。
- 代码尚未附带正式许可证文件，在确定之前视为保留所有权利。
