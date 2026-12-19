# NSBC 控制台（UI2）— 后端开发者 1 分钟上手

> **先说结论**：如果你使用 `make dev-docker`、`.deb`、`.rpm` 或离线 Tarball，**UI2 已经自动编好并打包进去了，你完全不需要关心本目录**。
> 全站只有这一套界面：访问 `/` 会自动 302 到 `/ui2/`。

---

## 1. 用 C / Rust 概念一秒看懂「构建式前端」

旧版静态控制台（`web/static/index.html` + `js/*.js`）已下线，全站只有 UI2 一套界面；
UI2（`web/ui2/`）就像 C / Rust 代码一样，**源码和编译产物是分开的**：

| 你熟悉的 C / Rust 概念 | UI2 对应路径 / 命令 | 说明 |
|---|---|---|
| `src/*.c` / `web/src/*.rs` | `web/ui2/src/` | **源码**（页面、路由、文案都在这里改） |
| `web/Cargo.lock` | `web/ui2/pnpm-lock.yaml` | **依赖锁文件**（自动维护，不要手改） |
| `build/nsbcd`（不入库） | `web/static/ui2/` | **编译产物**（在 `.gitignore` 中，编译后才生成） |
| `make` / `cargo build` | `make build-webui` | **编译 UI2**（没装 Node 也会自动用 Docker 编） |
| `cargo watch` | `make dev-webui` | **边改边看**（保存即刷新，无需手动重编） |

---

## 2. 日常只需要记住的 2 条命令（在仓库根目录执行）

### 场景 A：拉完最新代码，裸机跑服务想看到新版 `/ui2/`
```bash
# 一键编译 UI2 -> 产物落到 web/static/ui2/
# 本机有 pnpm/Node 直接秒编；本机完全没装 Node 但有 Docker，会自动起容器帮你编好
make build-webui
```
> 平时直接跑 `make web` / `make build-acme` / `cd web && make build-acme` 时，也会**自动顺带调用** `build-webui`（环境不足时只给黄色提示，绝不中断你的后端编译；如需显式跳过传 `WITH_WEBUI=0`）。

### 场景 B：要改页面文案、按钮或联调接口
```bash
# 启动热更新开发服（默认把 /api 代理到本机 https://127.0.0.1:443）
make dev-webui

# 如果后端跑在本地 Docker（8443 端口），指定代理目标即可：
NSBC_API_TARGET=https://127.0.0.1:8443 make dev-webui
```
启动后浏览器打开 `http://127.0.0.1:5173/ui2/`，修改 `web/ui2/src/` 下任意文件保存，页面会自动刷新；改完确认没问题后，再执行一次 `make build-webui` 生成静态产物即可。

---

## 3. 常见问题（FAQ）

- **为什么我刚 `git pull` 并启动 `nsbc-web`，打开 `/ui2/` 提示「UI2 尚未构建」？**
  因为编译产物 `web/static/ui2/` 在 `.gitignore` 里不入库。在仓库根目录跑一次 `make build-webui` 即可；不编只影响控制台页面，后端全部接口仍正常。根路径 `/` 会自动 302 跳到 `/ui2/`。
- **为什么我改了 `web/ui2/src/` 里的代码，刷新 `https://<host>/ui2/` 没变化？**
  因为 `nsbc-web` 读取的是编译产物 `web/static/ui2/`，不是源码目录。改完源码后跑一次 `make build-webui`（或开发期直接用 `make dev-webui` 边改边看）。
- **我的 Linux 服务器不想装 Node.js / pnpm 怎么办？**
  - 有 Docker：直接执行 `make build-webui`（脚本会自动用 `node:20-bookworm-slim` 容器编译并把产物写回 `web/static/ui2/`，不会污染宿主机）。
  - 生产服务器：推荐直接安装 `.deb` / `.rpm` / 离线 Tarball 或 Docker 镜像，这些交付物都已内置编译好的 UI2，目标机完全不需要 Node.js。
