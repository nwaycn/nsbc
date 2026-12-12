# NSBC 安全与架构技术债务台账

本文档记录 `refactor/arch-cleanup-security` 分支审定后**明确延后处理**的安全边界、架构拆分与工程化债务，供后续版本按优先级迭代消化。

---

## 一、安全架构债务

### DEBT-SEC-01：Web 控制面多租户隔离未全覆盖（高优先级 / 架构级）
- **现状**：
  - 合入上游 `9139596` 后，`web_users` 表（`web/src/db/schema.rs`）、JWT `Claims`（`web/src/auth/tokens.rs`）及 `cdrs`/`recordings` 列表查询已补齐基础 `tenant_id` 携带与过滤（已修正 L2 平台管理员跨租户 / L0·L1 绑定租户方向）。
  - 但 `GET /recordings/*path` 录音下载接口尚未校验租户归属，CDR 写入侧 `metadata` 当前仅写入 `"tenant"` 字符串而未与 `"tenant_id"` 对齐，且其余核心业务路由（`extensions`、`trunks`、`billing`、`queues`、`dialplan_rules`、`ivr_menus`、`ha_groups`、`time_groups` 等）仍未在服务端全线强绑定租户。
  - 当前控制面仅作为**单运营方内部运维后台（按 L0/L1/L2 角色分级）**部署时风险可控；**严禁在完成全路由租户强隔离前直接向多租户客户开放登录**。
- **目标改造方案**：
  1. `web_users` 新增 `tenant_id`（`NULL` 表示平台超管，非空表示租户管理员），签发 JWT `Claims` 携带 `tenant_id`。
  2. 提供统一提取器 `TenantScope`，平台超管可显式指定 `tenant_id`，租户管理员所有列表/单资源查询及 `PUT`/`DELETE` 强制在 SQL 层拼接 `AND tenant_id = ?`。
  3. `/recordings/*` 下载路径与 CDR 表强绑定租户目录前缀或数据库归属校验。

### DEBT-SEC-02：默认管理员初始化与 API 凭据脱敏
- **现状**：
  - 现有 Compose / deb / rpm / tarball 部署默认显式注入 `NSBC_DB_DSN`，跳过 `web/src/setup.rs` 首次运行向导；若未设 `NSBC_DEFAULT_ADMIN_PW`，`web/src/main.rs` 仍会回退至默认密码 `Admin123`。
  - `GET /extensions`、`GET /trunks`、`GET /ai-backends` 直接序列化返回明文 `password` / `ha1` / `llm_api_key` / `nsb_web_token`。
  - `/setup` 首次初始化接口已随上游 `9139596` 限制仅 loopback 访问，但尚未引入一次性控制台引导令牌（`setup_token`）。
- **目标改造方案**：
  1. 部署脚本首次安装时随机生成初始管理员密码（写入 `0600` 凭据文件并要求首次登录强制改密），彻底移除 `"Admin123"` 回退。
  2. 引入 API 脱敏 DTO（凭据字段仅返回 `has_secret: bool` 或掩码，更新时空值/占位符表示保持原值），前端表单同步适配。
  3. `/setup` 绑定一次性随机引导令牌或默认仅监听 `127.0.0.1`。

### DEBT-SEC-03：旧版前端下线、令牌存储与 CSP 收紧
- **现状**：
  - 为兼容旧版 `web/static/index.html` 的 Vue 运行时模板编译，`web/src/main.rs` 的 CSP 仍保留 `'unsafe-inline' 'unsafe-eval'`。
  - `web/ui2` 仍反向引用旧目录的 `/vendor/fontawesome.css` 和 `/js/jssip-3.10.0.min.js`，且 `refresh_token` 存于 `localStorage`。
- **目标改造方案**：
  1. 将 `jssip` 与 FontAwesome 纳入 `web/ui2/package.json` 构建管线，解除对 `web/static/` 的依赖。
  2. 旧版前端正式下线后移除 CSP 的 `'unsafe-eval'` 与 `'unsafe-inline'`，并将 `refresh_token` 迁移至 `HttpOnly; Secure; SameSite=Strict` Cookie。

### DEBT-SEC-04：C 核心中长期协议与并发安全债务
- **SIP Digest 防重放与算法升级**：`src/sip/sip_digest.c` 需补充 `nonce + nc` 滑动窗口防重放表、配置项禁止无 `qop` 降级、支持 RFC 8760 SHA-256。
- **HA 复制与心跳加密**：`src/ha/ha.c` 心跳/发现已升级为 HMAC-SHA256 + 常量时间比较，后续补充 `pseq` 单调递增防重放；`src/ha/ha_repl_transport.c` 升级为 mTLS/认证通道，并将 `notify_role`/`force_full_push` 全部收敛至 transport 单线程消除跨线程写 socket 竞态。
- **WebSocket 连接生命周期**：`src/net/ws_listener.c` 引入原子引用计数与句柄代号替代裸指针，断连及时回收 `ws_conn_t`（消除 OOM DoS）并补齐 RFC 6455 MASK 与控制帧长度校验。
- **B2BUA Originate、转接与录音转码并发债务**：`src/sip/b2b_originate.c` 需移除 60s 无额外引用计数轮询改事件回调；`src/sip/b2b_xfer.c` `b2b_transfer_call` 需提前置位 `xfer_active` 消除并发 REFER 窗口；`src/sip/b2b_diag.c` 与 `src/sip/b2b_ctrl.c` 需拆分共用 `dump_gen`/`dump_mark` 避免并发列表与 WS 清理互相干扰；`src/mod/recording/recording.c` 改用 `posix_spawn` + 后台转码队列消除信令阻塞与 `fork` 后非安全调用。
- **C 层热换表 RCU 化**：`src/core/stub_mods.c` 用现有 `mem_rcu.c` 替代 3 槽位固定数组延迟释放，避免高频 reload UAF。
- **客户端凭据安全存储**：`client/` Android 改用 `EncryptedSharedPreferences`、iOS 改用 Keychain、Desktop 改用 Electron `safeStorage`，并支持证书指纹钉扎（Certificate Pinning）。

---

## 二、代码目录架构与坏味道债务

### DEBT-ARCH-01：超大上帝文件拆分
| 文件 | 当前规模 | 建议拆分边界 |
| :--- | :---: | :--- |
| `src/sip/b2bua.c` | ~9,576 行（已完成 Phase 1：`b2b_{hooks,ha,diag,xfer,originate,ctrl}.c` 6 块，附 `t_b2b_split.c` 单测） | Phase 2 可继续按需拆分 `b2b_{cdr,uac,uas,msg}.c` |
| `web/src/db/mod.rs` | ~1,264 行（已拆出 dialect/batch/schema/cdr/sip_entities/pbx_config/billing_sec 7 模块，附 `db_split_tests.rs` 11 项 SQLite 单测） | 后续按需进一步按单实体拆 `repo/<domain>.rs` |
| `src/media/bridge/media_bridge.c` | ~5,462 行（已完成 Phase 1：剥离 `bridge_sdp.c` / `bridge_diag.c`，热路径零侵入，附 `t_media_bridge_split.c` 单测） | Phase 2 可按需拆分 `bridge_{xcode_neg,video_rec,hooks}.c` |
| `web/src/coreclient/mod.rs` | ~358 行（已拆出 types/parser/real/tests 4 模块，附 `coreclient_split_tests.rs` 单测） | 后续恢复 `tests.rs` 历史 `MockCore` 编译并完善单向依赖 |
| `src/mod/security/security.c` | ~1,124 行（已拆出 `sec_{internal.h,yaml.c,fail2ban.c,oam.c}` 4 模块，附 `t_security_split.c` 单测） | 后续按需进一步拆分 GeoIP 加载或 CIDR 快索引 |
| `src/core/signaling.c` | ~2,850 行 | 拆分 `sig_route_resolve.c`、`sig_ws_bridge.c` |
| `src/oam/call_commands.c` | ~2,450 行 | 按业务域下沉至各模块自注册 |
| `web/ui2/src/pages/{Webrtc,SecurityCenter,DialplanRules}.vue` | 981 / 910 / 868 行 | 抽出 `useWebrtcPhone.js`、`RuleTable.vue` 及子 Tab 组件 |

### DEBT-ARCH-02：Rust 控制面并发、数据库与依赖债
- 修复 `web/src/db/` 与 `ext_admin.rs` 中其余非事务 `LAST_INSERT_ID()` 跨连接池竞态、`create_sip_profile` 在 PostgreSQL 失败及多处字符串绑定整数列的 PG 类型不兼容（`account_topup` 事务化与 `update_extension` 漏列已在本分支修复）。
- 将 Argon2id 哈希/校验、同步 `std::fs`、`Command::new("nft")` 移出 Tokio worker 线程（改用 `spawn_blocking` / `tokio::fs` / `tokio::process`）。
- 消除 `RateLimiter::check` 与 `CaptchaStore` 锁内全表 O(N) `retain` 扫描。
- 清理已废弃的 `AccountStore` 启动死代码、`sync.rs` 不可达的 5 级重试分支、14 处重复 `TraceLayer`；替换已停止维护的 `serde_yaml` 并移除未使用的 `rust-embed`。

### DEBT-ARCH-03：测试、CI/CD 与外围子项目治理
- **恢复并接入 Rust 单元测试**：修复 `web/` 中 `MockCore` 变更导致的 52 处测试编译错误，并在 `.github/workflows/ci.yml` 开启 `cargo test`。
- **补齐 C 核心协议单测与 Fuzzing**：为 `src/parse/{sip,sdp,rtp,xml}`、`tcp_framer.c`、`ws_listener.c`、`sip_digest.c`、`ha_repl_transport.c` 补齐单测与 `libFuzzer`。
- **供应链加固**：GitHub Actions 锁定 40 位 Commit SHA、基础镜像锁定 `@sha256` digest、`builder-rpm.Dockerfile` 增加 `rustup`/`nfpm` SHA256 校验、CI 接入 `cargo audit` / Trivy / Gitleaks / ShellCheck。
- **前端工程化**：补齐 `web/ui2` 309 处硬编码中文的 i18n 词条、统一绕过 `API` 封装的 6 处手写 `fetch()`、引入 ESLint 与 Vitest。
- **外围大子项目评估**：后续可考虑将 `examples/event_client/go/ai_agent`（1.2 万行独立 SaaS 外呼平台）与 `client/`（多端软电话）拆仓独立维护，并彻底移除已废弃的 `go-ai-engine/`。

---

## 三、Git 历史大对象彻底清洗说明

本分支已从当前工作树与索引彻底删除 536MB `examples/event_client/rust/target/`、11.5MB `dist/*.tar.gz`、历史压测日志与破损翻译备份，并补全 `.gitignore` / `.dockerignore`。

因 `.git` 历史对象库（~135MB）仍保留上游早期提交的大体积 blob，且重写历史会改变所有提交 SHA（影响 `.worktrees/` 及 `upstream` 共同祖先），已提供安全隔离脚本：

```bash
# 1. 演练查看可回收大对象清单（不改动仓库）
bash scripts/ops/purge-git-history-artifacts.sh

# 2. 在独立同级裸镜像中执行 git-filter-repo 清洗与 gc（不破坏当前工作区）
bash scripts/ops/purge-git-history-artifacts.sh --execute
```

待合入 `main` 并做好协作者同步窗口后，按脚本末尾提示核验并推送清洗后的镜像即可将远程与本地 `.git` 体积缩减至约 10MB 左右。
