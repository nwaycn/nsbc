#include "cfg_schema.h"

/* REQ-CFG-004：核心 Schema（P0 键集合）。
 * flags：默认 0=黑名单（变更需重启）；CGF_HOT=白名单热加载；
 *        CGF_SECRET=敏感；CGF_PROM_MIGRATE=仅先开后关（指标迁移期）。 */
static const cfg_desc_t k_core[] = {
    /* ---- REQ-CFG-006：配置 schema 版本（顶层键）。默认 "1.0" 兜底无该
     * 字段的首版文件；flags=0（黑名单）：禁止运行时改写，跨版本升级
     * 只能走离线 config migrate（reload 改它必被 E_NEED_RESTART 拒绝）。 */
    {"config_version", CGT_STR, CGF_RESTART, "1.0", NULL, 0, 0},

    /* ---- 日志 / OBS ---- */
    {"log.level", CGT_ENUM, CGF_HOT, "info",
     "emerg,alert,crit,err,warn,notice,info,debug", 0, 0},
    {"log.path", CGT_STR, CGF_RESTART, "/var/log/nsbc/nsbc.log", NULL, 0, 0},
    {"log.audit_path", CGT_STR, CGF_RESTART, "/var/log/nsbc/audit.log", NULL,
     0, 0},
    {"log.ring_slots", CGT_INT, CGF_RESTART, "512", NULL, 128, 8192},

    /* ---- 核心运行时 ---- */
    /* P3: core.workers 改 CGF_HOT——SIGHUP reload 时触发 wpool_resize() 动态扩缩 */
    {"core.workers", CGT_INT, CGF_HOT, "1", NULL, 0, 64}, /* 0=按 CPU */
    {"core.workers_max", CGT_INT, CGF_RESTART, "64", NULL, 1, 64}, /* 预分配槽位上限 */
    {"core.worker_queue", CGT_INT, CGF_RESTART, "4096", NULL, 256, 1048576},
    /* P2/P3: reactor 数量；多 reactor 已实现，保持 CGF_RESTART（reactor 线程启动后不建议热更） */
    {"core.reactors", CGT_INT, CGF_RESTART, "1", NULL, 1, 64},
    /* core.max_calls 默认 20000 与 signaling.c 运行时统一默认值及安全硬上限对齐。
     * 历史默认 100000 会在启动时被运行时硬钳到 20000（静默截断）；现默认即生效值，
     * 用户显式配置更高值仍允许声明（上限保留 10000000），启动时若被硬上限钳小会打
     * LOG_WARN 明示。实际容量同时受 signal arena、B2B slab 及媒体端口预算约束：
     * 本地 RTP/RTCP 按偶数对预留（rtp.port_start~rtp.port_end 共 50000 端口时，
     * 单本地 IP 纯音频双中继腿桥接每通占 4 端口，理论约 12500 通，rtcp-mux 不减本地预留）。 */
    {"core.max_calls", CGT_INT, CGF_RESTART, "20000", NULL, 1, 10000000},
    {"core.timer_tick_ms", CGT_INT, CGF_RESTART, "100", NULL, 10, 1000},
    {"core.drain_max_ms", CGT_INT, CGF_HOT, "30000", NULL, 0, 600000},
    {"core.deploy_profile", CGT_ENUM, CGF_RESTART, "standalone-sbc",
     "standalone-sbc,pbx,fusion", 0, 0},

    /* ---- 内存五域（MiB，7.1.5） ---- */
    {"mem.signal_mb", CGT_INT, CGF_RESTART, "256", NULL, 16, 65536},
    {"mem.packet_mb", CGT_INT, CGF_RESTART, "1024", NULL, 16, 65536},
    {"mem.media_mb", CGT_INT, CGF_RESTART, "512", NULL, 16, 65536},
    {"mem.transcode_mb", CGT_INT, CGF_RESTART, "256", NULL, 0, 65536},
    {"mem.record_mb", CGT_INT, CGF_RESTART, "256", NULL, 0, 65536},
    {"mem.hugepage", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"mem.guard_band", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},

    /* ---- 通话录音（REQ-REC-001~004，P1） ---- */
    {"recording.enabled", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"recording.path", CGT_STR, CGF_HOT, "/var/lib/nsbc/recordings", NULL, 0, 0},
    {"recording.policy", CGT_ENUM, CGF_HOT, "manual",
     "always,manual,never,dialplan", 0, 0},
    {"recording.mode", CGT_ENUM, CGF_RESTART, "mixed",
     "single,mixed,separate", 0, 0},
    {"recording.format", CGT_ENUM, CGF_HOT, "wav",
     "wav,mp3,opus,mp4", 0, 0},
    {"recording.max_concurrent", CGT_INT, CGF_HOT, "128", NULL, 1, 1024},
    {"recording.max_mb_per_file", CGT_INT, CGF_HOT, "512", NULL, 16, 65536},
    {"recording.encrypt", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},

    /* ---- 出局注册（REQ-SIP-OUT-001，P1） ---- */
    {"outbound.register_trunks", CGT_STR, CGF_HOT, "", NULL, 0, 0},

    /* ---- 网络 ---- */
    {"net.reuseport", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"net.rcvbuf_kb", CGT_INT, CGF_HOT, "4096", NULL, 64, 1048576},
    {"net.sndbuf_kb", CGT_INT, CGF_HOT, "4096", NULL, 64, 1048576},
    {"net.sip_listen_ip", CGT_STR, CGF_RESTART, "0.0.0.0", NULL, 0, 0},
    {"net.sip_udp_port", CGT_INT, CGF_RESTART, "5060", NULL, 1, 65535},
    {"net.sip_tcp_port", CGT_INT, CGF_RESTART, "5060", NULL, 1, 65535},
    {"net.sip_tls_port", CGT_INT, CGF_RESTART, "5061", NULL, 1, 65535},
    {"net.sip_max_msg", CGT_INT, CGF_RESTART, "16384", NULL, 2048, 65535},
    {"net.tcp_conn_max", CGT_INT, CGF_HOT, "100000", NULL, 64, 2000000},
    /* 每 IP 并发连接上限，防 SYN flood；0=默认 50 */
    {"net.tcp_conn_per_ip", CGT_INT, CGF_HOT, "50", NULL, 0, 4096},
    /* TCP/TLS idle 超时毫秒（运营商 NAT 超时通常 60-300s，30000=30s 偏保守）
     * 注：当前写入 TCP_USER_TIMEOUT（限制未确认数据重传超时，并非应用层空闲连接
     * 存活时长）；传输层不据此做 30s 无收包断连，以免误断静默期 SIP TCP 长连接。 */
    {"net.tcp_idle_timeout_ms", CGT_INT, CGF_HOT, "30000", NULL, 5000, 600000},
    {"net.tls_enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"net.tls_cert", CGT_STR, CGF_RESTART, "/etc/nsbc/tls/cert.pem", NULL, 0,
     0},
    {"net.tls_key", CGT_STR, CGF_SECRET | CGF_RESTART,
     "file:/etc/nsbc/tls/key.pem", NULL, 0, 0},
    {"net.tls_min_version", CGT_ENUM, CGF_RESTART, "1.2", "1.2,1.3", 0, 0},
    {"net.dns_ttl_s", CGT_INT, CGF_HOT, "60", NULL, 0, 3600},

    /* ---- SIP 事务（RFC3261 定时器，单位 ms） ---- */
    {"sip.t1_ms", CGT_INT, CGF_HOT, "500", NULL, 50, 5000},
    {"sip.t2_ms", CGT_INT, CGF_HOT, "4000", NULL, 500, 16000},
    {"sip.t4_ms", CGT_INT, CGF_HOT, "5000", NULL, 500, 20000},
    {"sip.timer_d_ms", CGT_INT, CGF_HOT, "32000", NULL, 1000, 120000},
    {"sip.ring_noanswer_timeout_s", CGT_INT, CGF_HOT, "60", NULL, 5, 3600},
    /* REQ-DP-TIMEOUT-001：originate 发起 B-leg 等待接通的默认超时（秒）。
     * 默认 50s（比 ring_noanswer=60s 短，外呼更积极失败）；0=回退 ring_noanswer_timeout_s。
     * dialplan rule / OAM brace var {originate_call_timeout=N} 可 override。
     * 仅对 originate 创建的 call 生效，入站 INVITE 不受影响。 */
    {"sip.originate_call_timeout_s", CGT_INT, CGF_HOT, "50", NULL, 0, 3600},
    /* REQ-ORIGINATE-005：originate 呼出后的最长通话时长（秒）。
     * 默认 0 = 不限制；>0 则到期自动 BYE（cause=486）。
     * 仅对 originate 呼出生效，不影响入站 INVITE。生产可设 3600(1h)/7200(2h) 封顶。 */
    {"sip.originate_caller_timeout_s", CGT_INT, CGF_HOT, "0", NULL, 0, 86400},
    /* PBX 基础：180/183 ringing 60s 无应答 → 向 A 腿发 480 Temporarily Unavailable */
    /* REQ-SIP-DIV-001 P0：302/380 自动重定向 */
    {"sip.auto_redirect_302", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"sip.max_redirects", CGT_INT, CGF_HOT, "5", NULL, 0, 20},
    {"sip.udp_cl_strict", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"sip.user_agent", CGT_STR, CGF_HOT, "NSBC", NULL, 0, 0},
    /* REQ-SEC-004 拓扑隐藏 P0：入向剥外部指纹头，出向剥内部路由头。
     * enabled=false（安全默认关）；设 true 启用 ingress+egress 双侧剥离。 */
    {"sip.topo_hide.enabled", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    /* trusted_net_cidr：可信域间中继网段（CIDR 列表，空=全网不可信，全剥 PAI/RR） */
    {"sip.topo_hide.trusted_net_cidr", CGT_STR, CGF_HOT, "", NULL, 0, 0},
    /* strip_via_branch：入向剥上游 Via 中 received/rport/mp 参数（默认开） */
    {"sip.topo_hide.strip_via_branch", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    /* strip_record_route：入向剥内部 RR（默认开） */
    {"sip.topo_hide.strip_record_route", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    /* strip_p_headers：入向剥 PAI/PPI/P-Early-Media（不可信来流，默认开） */
    {"sip.topo_hide.strip_p_headers", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    /* privacy_id：RFC 3323 强制 Privacy:id + PAI 匿名化（display=Anonymous, host 置空）。
     * 开启后 strip_p_headers 不再剥 PAI —— 改为匿名化（更符合隐私语义）；
     * P-Preferred-Identity / P-Early-Media 仍然整链剥 */
    {"sip.topo_hide.privacy_id", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    /* privacy_critical：RFC 3323 Privacy:id;critical — 比 privacy_id 更严格：
     * 对端如果不支持匿名，nsbc 应该返回 424 Failed Dependency 而不是继续；
     * 当前 P3 版本注入 Privacy:id;critical 头 + 匿名化 PAI（424 判定挪 P4） */
    {"sip.topo_hide.privacy_critical", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    /* privacy_mode（P4-3，推荐替代 privacy_id/privacy_critical 两个 boolean）：
     * RFC 3323 完整模式："none"/"id"/"user"/"critical"/"id;critical"
     * "none"        — 不做隐私（默认安全关）
     * "id"          — 匿名化 PAI（display=Anonymous, host/port/user 全清）
     * "user"        — 只清 userinfo（PAI user 清 0，host 保留）
     * "critical"    — 等价 "id;critical"
     * "id;critical" — 最强：匿名化 + 无法满足时返回 424 Failed Dependency */
    {"sip.topo_hide.privacy_mode", CGT_STR, CGF_HOT, "none", NULL, 0, 0},
    /* strip_fingerprints：批量剥开关（=1 等价 strip_server_ua + strip_via_branch + strip_record_route，
     * 用一次 mask sweep 替代多次单 type strip）。开启后会覆盖 strip_via_branch 精细处理
     *（直接 Via 整链剥）；trusted=1 时只剥 3 个指纹头（Server/UA/Organization），Via/RR 保留 */
    {"sip.topo_hide.strip_fingerprints", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    /* strip_server_ua：入/出向剥 Server/User-Agent 指纹（默认开） */
    {"sip.topo_hide.strip_server_ua", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    /* rewrite_contact：出向 Contact/RR host → edge_name（默认关，需配 edge_name） */
    {"sip.topo_hide.rewrite_contact", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    {"sip.topo_hide.edge_name", CGT_STR, CGF_HOT, "", NULL, 0, 0},
    {"sip.enable_udp", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"sip.enable_tcp", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"sip.realm", CGT_STR, CGF_RESTART, "nsbc.local", NULL, 0, 0},
    {"sip.extern_ip", CGT_STR, CGF_RESTART, "", NULL, 0, 0},
    {"sip.digest_secret", CGT_STR, CGF_SECRET | CGF_RESTART,
     "file:/etc/nsbc/digest.key", NULL, 0, 0},
    /* ---- 分机预填充（P0 静态表；P1 从 DB/API 热加载） ----
     * 格式："user=ha1hex,user=ha1hex,..."；ha1hex 为 32 字符 MD5(user:realm:password) */
    {"sip.extensions", CGT_STR, CGF_RESTART, "", NULL, 0, 0},
    /* ---- Dialplan 规则（P0 简单规则集） ----
     * 单条格式："match_pattern:layer:target[:strip][:add_prefix]"
     * layer: 0=EXT(分机内呼), 1=BIZ(业务号), 2=OUT(出局)
     * 多条用 '|' 分隔；空表示不加载任何规则 */
    {"dialplan.rules", CGT_STR, CGF_RESTART, "", NULL, 0, 0},
    {"media.allow_bypass", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    {"media.trust_private", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"registrar.rps_per_aor", CGT_INT, CGF_HOT, "0", NULL, 0, 10000},

    /* ---- RTP/媒体 ---- */
    {"rtp.port_start", CGT_INT, CGF_RESTART, "10000", NULL, 1024, 65000},
    {"rtp.port_end", CGT_INT, CGF_RESTART, "59999", NULL, 1024, 65535},
    {"rtp.latching", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"rtp.dscp", CGT_INT, CGF_HOT, "46", NULL, 0, 63},
    {"rtp.ssrc_grace_ms", CGT_INT, CGF_HOT, "500", NULL, 0, 10000},
    {"rtp.rtcp_interval_ms", CGT_INT, CGF_HOT, "5000", NULL, 500, 60000},
    {"media.default_mode", CGT_ENUM, CGF_HOT, "relay",
     "bypass,relay,transcode", 0, 0},

    /* ---- NAT / ICE / STUN / TURN（REQ-WEBRTC-001） ---- */
    {"nat.stun.enabled", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"nat.stun.port", CGT_INT, CGF_RESTART, "3478", NULL, 1, 65535},

    /* ---- SIP over WebSocket（REQ-WS-001） ---- */
    {"sip.ws.enabled", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},
    {"sip.ws.port", CGT_INT, CGF_RESTART, "5062", NULL, 1, 65535},
    {"sip.ws.tls", CGT_BOOL, CGF_RESTART, "true", NULL, 0, 0},

    /* ---- B2BUA 核心 ---- */
    /* relay 异步创建等待上限毫秒（DTLS/WebRTC 场景 relay 异步建） */
    {"b2b.relay_wait_ms", CGT_INT, CGF_HOT, "2000", NULL, 100, 30000},

    /* ---- 注册 ---- */
    {"registrar.min_expires", CGT_INT, CGF_HOT, "60", NULL, 10, 3600},
    {"registrar.default_expires", CGT_INT, CGF_HOT, "600", NULL, 60, 86400},
    {"registrar.max_expires", CGT_INT, CGF_HOT, "600", NULL, 60, 86400},
    /* FS sip-force-expires: 0=不强制；>0=完全覆盖客户端 exp（公网部署推荐 1800） */
    {"registrar.force_expires", CGT_INT, CGF_HOT, "0", NULL, 0, 86400},
    /* FS sip-expires-max-deviation: force_expires ± jitter 随机化防风暴（默认 0 关闭） */
    {"registrar.expires_jitter_s", CGT_INT, CGF_HOT, "0", NULL, 0, 3600},
    /* FS multiple-registrations: 1=允许多 Contact 同 AoR（默认）；0=只保留最新 */
    {"registrar.multiple_registrations", CGT_INT, CGF_HOT, "1", NULL, 0, 1},
    /* FS max-registrations-per-extension: 0=不限；>0=每个分机号最多 N 个同时注册 */
    {"registrar.max_registrations_per_ext", CGT_INT, CGF_HOT, "0", NULL, 0, 1024},
    /* ★ 调试开关：1=跳过所有 auth + fence 检查，REGISTER 直接 200 OK
     * 排查 UDP conntrack 丢包 / auth 重试风暴用。排完必须改回 0！生产环境绝不能开。
     *
     * 安全：默认值必须是 0（关闭）。任何部署漏配 YAML 时不应自动跳过
     * digest auth / security fence / ha1 user-exists 三项核心安全检查。 */
    {"registrar.force_register_ok", CGT_INT, CGF_HOT, "0", NULL, 0, 1},
    /* NAT 场景强制短 expires：0=不强制；>0=检测到 NAT 时 exp 压到 min(exp, val)。
     * 默认 120s=2min → 客户端每 60s 刷新 REGISTER（expires/2），
     * 远快于家用 NAT UDP conntrack 300s 超时 → 保持 NAT 映射活跃。
     * 公网直连分机（无 NAT 检测）不受影响。 */
    {"registrar.nat_expires_short", CGT_INT, CGF_HOT, "120", NULL, 0, 3600},
    {"registrar.max_contacts", CGT_INT, CGF_HOT, "10", NULL, 1, 20},
    {"registrar.rps_global", CGT_INT, CGF_HOT, "0", NULL, 0, 1000000},
    {"registrar.rps_per_ip", CGT_INT, CGF_HOT, "0", NULL, 0, 100000},

    /* ---- Security（auto-ban / GeoIP / fence）---- */
    {"security.auto_ban", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"security.block_on_register", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    {"security.block_on_invite", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},
    {"security.authfail_threshold", CGT_INT, CGF_HOT, "5", NULL, 1, 1000},
    {"security.authfail_window_s", CGT_INT, CGF_HOT, "60", NULL, 1, 86400},
    {"security.ban_duration_s", CGT_INT, CGF_HOT, "3600", NULL, 1, 604800},
    /* 递进封禁上限：strikes 翻倍增长到此即封顶，0=不限；CGNAT 场景建议 86400=1天 */
    {"security.ban_duration_max_s", CGT_INT, CGF_HOT, "604800", NULL, 0, 604800},
    {"security.ratelimit_regs", CGT_INT, CGF_HOT, "20", NULL, 0, 100000},
    {"security.ratelimit_window_s", CGT_INT, CGF_HOT, "60", NULL, 1, 3600},
    {"security.blacklist_cidrs", CGT_STR, CGF_HOT, "", NULL, 0, 0},
    {"security.ua_blacklist", CGT_STR, CGF_HOT, "", NULL, 0, 0},
    {"security.deny_cidr_file", CGT_STR, CGF_HOT, "", NULL, 0, 0},
    {"security.allow_cidr_file", CGT_STR, CGF_HOT, "", NULL, 0, 0},

    /* ---- Endpoints HA1 缓存（分机凭证库 L1/L2 缓存调优）---- */
    {"ep.cache_ttl_s", CGT_INT, CGF_HOT, "300", NULL, 30, 3600},
    {"ep.uds_timeout_ms", CGT_INT, CGF_HOT, "50", NULL, 10, 500},

    /* ---- DB（REQ-DB-001~007） ---- */
    {"db.driver", CGT_ENUM, CGF_RESTART, "sqlite",
     "sqlite,mysql,postgres,none", 0, 0},
    {"db.dsn", CGT_STR, CGF_SECRET | CGF_RESTART,
     "file:/var/lib/nsbc/nsbc.db", NULL, 0, 0},
    {"db.pool_size", CGT_INT, CGF_RESTART, "8", NULL, 1, 256},
    {"db.group_commit_ms", CGT_INT, CGF_HOT, "10", NULL, 1, 100},
    {"db.group_commit_rows", CGT_INT, CGF_HOT, "100", NULL, 1, 1000},

    /* ---- 配置快照与回滚（REQ-CFG-006/008；快照目录随部署注入） ---- */
    {"system.config_snapshot_dir", CGT_STR, CGF_RESTART,
     "/var/lib/nsbc/config-snapshots", NULL, 0, 0},
    {"system.config_snapshot_keep", CGT_INT, CGF_HOT, "20", NULL, 1, 200},

    /* ---- OAM / 指标 ----
     * 三个 *.sock 路径已硬编码 /var/run/nsbc/（代码不再读取），
     * 条目保留仅供 config.export 展示一致，避免误导。 */
    {"oam.metrics_enabled", CGT_BOOL, CGF_HOT, "true", NULL, 0, 0},
    {"oam.metrics_bind", CGT_STR, CGF_HOT | CGF_PROM_MIGRATE,
     "127.0.0.1:9100", NULL, 0, 0},
    {"oam.control_sock", CGT_STR, CGF_RESTART,
     "unix:/var/run/nsbc/control.sock", NULL, 0, 0},
    {"oam.data_sock", CGT_STR, CGF_RESTART,
     "/var/run/nsbc/data.sock", NULL, 0, 0},
    /* 2026-10-20: oam.esl_sock 已暂停（control.sock 提供全部 OAM，
     * data.sock 推事件，esl.sock 从未被实际使用）。
     * 后续补充：统一 ESL/MI 服务通过下方 esl.* 配置按需恢复启用（默认 esl.enabled=1，
     * 由 oam_module 读取并传入 esl_start；监听地址/端口/口令变更需重启）。
     * esl.enabled 用 CGT_INT（0/1）而非 CGT_BOOL：读取方使用 cfg_get_int（strtol），
     * CGT_BOOL 默认 "true" 会被 strtol 解析成 0（与 multiple_registrations 等一致）。
     * esl.password 带 CGF_SECRET：config show/export 默认脱敏为 ****，禁止在线 config set；
     * 默认空口令时 esl_server 仅启用本机 0600 UDS，自动关闭 TCP 监听（P0-4 安全约束）。 */
    {"esl.enabled", CGT_INT, CGF_RESTART, "1", NULL, 0, 1},
    {"esl.uds_path", CGT_STR, CGF_RESTART, "/var/run/nsbc/esl.sock", NULL, 0, 0},
    {"esl.tcp_addr", CGT_STR, CGF_RESTART, "127.0.0.1:8021", NULL, 0, 0},
    /* TCP 源地址准入（逗号分隔 CIDR/IP，IPv4/IPv6 混配）。
     * 默认放行本机回环 + RFC1918 私网 + IPv6 回环/ULA/链路本地；
     * "any"/"*"/"all" 才放行任意源（不推荐）。仅作用于 TCP，UDS 不受影响。 */
    {"esl.allow_ips", CGT_STR, CGF_RESTART,
     "127.0.0.0/8,10.0.0.0/8,172.16.0.0/12,192.168.0.0/16,::1/128,fc00::/7,fe80::/10",
     NULL, 0, 0},
    {"esl.max_clients", CGT_INT, CGF_RESTART, "64", NULL, 1, 256},
    {"esl.password", CGT_STR, CGF_SECRET | CGF_RESTART, "", NULL, 0, 0},

    /* ---- Dialplan 外置路由决策（ext_http app，等价 FS mod_xml_curl） ----
     * app_chain 里写 {"app":"ext_http","data":"<url>"} 即触发：
     * POST 呼叫上下文到 url → 外部返回 {"action":"allow|deny|park","vars":{...}}。
     * on_miss=skip（默认）未命中走本地路由并异步预热缓存；wait 则挂起等待。
     * 全部 CGF_RESTART：改完需重启（worker/缓存/定时器在启动期建立）。 */
    {"dialplan.ext_http.enabled", CGT_INT, CGF_RESTART, "0", NULL, 0, 1},
    {"dialplan.ext_http.url", CGT_STR, CGF_RESTART, "", NULL, 0, 0},
    {"dialplan.ext_http.timeout_ms", CGT_INT, CGF_RESTART, "600", NULL, 50, 3000},
    {"dialplan.ext_http.cache_ttl_s", CGT_INT, CGF_RESTART, "60", NULL, 0, 3600},
    {"dialplan.ext_http.on_miss", CGT_STR, CGF_RESTART, "skip", NULL, 0, 0},
    {"dialplan.ext_http.on_fail", CGT_STR, CGF_RESTART, "continue", NULL, 0, 0},
    {"dialplan.ext_http.prefix_len", CGT_INT, CGF_RESTART, "6", NULL, 0, 15},
    /* worker 池：1 = 单线程（默认，行为与初版一致）；上限受 min(配置, nproc-1) 约束。
     * 线程小栈 512KB + nice(+5)，只在首次真实抓取时懒启动。 */
    {"dialplan.ext_http.workers", CGT_INT, CGF_RESTART, "1", NULL, 1, 16},
    /* 待处理队列封顶：满了直接丢弃并降级走本地路由（不影响呼叫建立）。 */
    {"dialplan.ext_http.queue_max", CGT_INT, CGF_RESTART, "4096", NULL, 16, 65536},
    /* target=external:<url> 同步咨询超时：在信令线程执行，必须短。 */
    {"dialplan.ext_http.resolve_timeout_ms", CGT_INT, CGF_RESTART, "200", NULL, 20, 2000},

    /* ---- HA（P0 主备仲裁；Hitless 为 P1） ---- */
    {"ha.enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"ha.peer", CGT_STR, CGF_RESTART, "", NULL, 0, 0},
    {"ha.heartbeat_ms", CGT_INT, CGF_HOT, "500", NULL, 50, 10000},
    {"ha.failover_ms", CGT_INT, CGF_HOT, "3000", NULL, 100, 60000},
    {"ha.priority", CGT_INT, CGF_HOT, "100", NULL, 1, 65535},
    /* ---- HA P1 状态复制 ---- */
    {"ha.replica.enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"ha.replica.port", CGT_INT, CGF_RESTART, "5071", NULL, 1024, 65535},
    {"ha.replica.ring_cap", CGT_INT, CGF_RESTART, "8192", NULL, 1024, 65536},
    {"ha.replica.payload_max", CGT_INT, CGF_RESTART, "4096", NULL, 512, 65536},
    {"ha.replica.lag_warn", CGT_INT, CGF_HOT, "10000", NULL, 0, 1000000},
    {"ha.replica.full_resync_interval", CGT_INT, CGF_HOT, "0", NULL, 0, 86400},
    /* ---- HA P1 BFD 亚秒探测 ---- */
    {"ha.bfd.enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"ha.bfd.local_discriminator", CGT_INT, CGF_RESTART, "1", NULL, 1, 16777215},
    {"ha.bfd.desired_min_tx_interval", CGT_INT, CGF_HOT, "200", NULL, 50, 5000},
    {"ha.bfd.required_min_rx_interval", CGT_INT, CGF_HOT, "200", NULL, 50, 5000},
    {"ha.bfd.detect_multiplier", CGT_INT, CGF_HOT, "3", NULL, 1, 10},
    /* ---- HA P1 Hitless Upgrade ----
     * 不走 SHM（已改用 replica FULL push + STANDBY rebuild_from_buf 方案）
     * ha.hitless.shm_prefix 已于 2026-11-14 删除（P0-2 死配置清理） */
    {"ha.hitless.enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"ha.hitless.freeze_ms", CGT_INT, CGF_HOT, "1000", NULL, 100, 60000},
    {"ha.hitless.upgrade_timeout_ms", CGT_INT, CGF_HOT, "10000", NULL, 1000, 300000},

    /* ---- HA 健康门参数（原硬编码于 ha_health.c，2026-11-14 配置化 P1-4） ----
     * 用户只配想覆盖的阈值，不配走 ha_health.c apply_defaults：
     *   evlag 200/1000, cpu 80/95, rss 0=不判。全部 CGF_RESTART —
     *   健康门仲裁阈值在运行中热切换可能产生误判定，建议重启生效。 */
    {"ha.health.evlag_warn_ms", CGT_INT, CGF_RESTART, "200", NULL, 50, 5000},
    {"ha.health.evlag_fail_ms", CGT_INT, CGF_RESTART, "1000", NULL, 100, 10000},
    {"ha.health.cpu_warn_pct",  CGT_INT, CGF_RESTART, "80",   NULL, 30, 99},
    {"ha.health.cpu_fail_pct",  CGT_INT, CGF_RESTART, "95",   NULL, 50, 99},
    {"ha.health.rss_warn_mb",   CGT_INT, CGF_RESTART, "0",    NULL, 0, 65536},

    /* ---- 计费（REQ-PBX-BILL-001，默认关闭；Phase 1.6 资金闭环完成后生产环境开启） ----
     * billing.enabled=false → C 侧跳过 CDR hook 注册 + INVITE pre-auth 检查 +
     *                         L4 实时扣费 tick + L5 OVERDRAWN kill。
     *                         计费逻辑全旁路，不影响任何其他模块。
     * true  开计费：需要 accounts.reload 至少推一个账户 + 配好 rate_plans/rate_plan_entries。 */
    {"billing.enabled", CGT_BOOL, CGF_HOT, "false", NULL, 0, 0},

    /* ---- Web 边车（第 14 章，默认关闭） ---- */
    {"web.enabled", CGT_BOOL, CGF_RESTART, "false", NULL, 0, 0},
    {"web.bind", CGT_STR, CGF_RESTART, "127.0.0.1:8443", NULL, 0, 0},
};

int cfg_schema_register_core(cfg_t *c)
{
    return cfg_schema_declare(c, k_core,
                              (unsigned)(sizeof(k_core) / sizeof(k_core[0])));
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
