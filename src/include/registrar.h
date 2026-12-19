#ifndef NSBC_REGISTRAR_H
#define NSBC_REGISTRAR_H

/* 注册处理核心（REQ-REG / 说明书 6.1.2，P0）
 *
 * - REGISTER 无 Authorization → 401 + RFC2617 Digest 质询（nonce 签名）；
 * - HA1 由 endpoints 凭证模块回调提供，明文密码不入本模块；
 * - 注册风暴防护：IP / AoR / 全局三级令牌桶，超限 503 + Retry-After。
 *   ★ 开源默认 0 = 不限流（REGISTER 消耗极少资源，核心并发限制在 INVITE 侧）；
 *     生产环境如需防注册风暴，显式设置 registrar.rps_per_ip / rps_per_aor / rps_global。
 * - 绑定增删改/Contact:* 注销/幂等刷新，过期时间由位置库统一扫描；
 * - 423 Interval Too Brief：expires 小于 min_expires。
 *
 * 无状态应答（REGISTER 经 UDP，重传幂等：无凭证重质询、有凭证幂等刷新）。
 */
#include "location_db.h"
#include "sip_digest.h"
#include "sip_msg.h"
#include "sip_transport.h"
#include "sip_txn.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct reg_core reg_core_t;

typedef struct {
    loc_db_t *db;
    sip_transport_t *tr;
    digest_ha1_fn ha1_cb;
    void *ha1_ud;
    const char *realm;
    const char *digest_secret;
    uint64_t nonce_ttl_ms;
    int min_expires;     /* 默认 60s */
    int max_expires;     /* 默认 3600s */
    int default_expires; /* 默认 3600s */
    int force_expires;   /* FS sip-force-expires: 0=不强制；>0=强制覆盖所有客户端 exp（秒） */
    int expires_jitter_s;/* FS sip-expires-max-deviation: force_expires ± jitter 随机化（秒，防注册风暴） */
    int multiple_registrations; /* FS multiple-registrations: 1=允许多 Contact 同 AoR（默认）；0=只保留最新 */
    int max_registrations_per_ext; /* FS max-registrations-per-extension: 0=不限；>0=每个分机号最多 N 个同时注册 */
    int force_register_ok; /* ★ 调试开关：1=跳过所有 auth 检查，直接让 REGISTER 200 OK（排查 UDP 401 丢包用，排完必须关！） */
    int nat_expires_short; /* NAT 场景强制短 expires（秒）：0=不强制；>0=检测到 NAT 时把 exp 压到 min(exp, nat_expires_short)。默认 120s=2min，让客户端每 1min 刷新一次，远快于家用 NAT UDP conntrack 300s 超时 */
    int ip_cps;          /* 单 IP 每秒 REGISTER 上限，0 = 不限（开源默认 0） */
    int aor_cps;         /* 单 AoR 每秒上限，0 = 不限（开源默认 0） */
    int global_cps;      /* 全局每秒上限，0 = 不限（开源默认 0） */
    int retry_after_s;   /* 限流时 Retry-After 秒数，默认 30 */
    /* RFC 3608 Service-Route 生成主机：空 = 不发（默认）。
     * ★ 2026-11-14 "错误的网关"事故教训：此前无条件发 <sip:{realm};lr>，
     *   realm 是公网客户端永远无法解析的内部域名（如 nsbc.local），
     *   遵循 RFC 3608 的 UA 会把它拷进路由集 → 后续请求 DNS 解析失败
     *   → pjsip 报 502 Bad Gateway（MicroSIP 显示"错误的网关"）。
     *   非 IMS 部署不需要此头；确需 IMS 语义时显式配置可路由地址。 */
    char service_route_host[128];
} reg_cfg_t;

int reg_core_create(const reg_cfg_t *cfg, reg_core_t **out);
void reg_core_destroy(reg_core_t *r);

/* 直接作为 b2b_cfg_t.on_register 挂接（ud 必须为 reg_core_t*）
 * txn 是 server 侧事务指针，用于 txn_send_response 让 txn 自动吸收重传 */
int reg_on_register(sip_tr_proto_t proto, const nsbc_sa_t *src,
                    sip_msg_t *msg, const char *raw, size_t rawlen,
                    sip_txn_t *txn, void *ud);

/* OBS 计数 */
uint64_t reg_total(reg_core_t *r);
uint64_t reg_rejected(reg_core_t *r);
uint64_t reg_throttled(reg_core_t *r);

/* 注册快照推送到 Rust 侧 obs_sub/DB（UDS FT_DATA_PUSH "register"）。
 * expires_sec=0 表示 terminal deregister → Rust 侧 DELETE；
 * expires_sec>0 表示 active register → 刷新 expires_at。
 * 由 reg_on_register 成功路径 + loc_sweep 过期扫描回调路径调用。 */
void reg_push(const loc_binding_t *b, long expires_sec);

/* 冷启动 DB 注册表清空 tick（建议启动后 3s 起快速重试，另外挂在 60s sweep 兜底）。
 * 条件：HA 角色 ACTIVE && loc_db 为空 && UDS 链路就绪 → 推一次
 * UDS "register_clear"（payload: {"clear_before":"<ISO>"}），Rust 侧删除
 * registrations.updated_at < clear_before 的行（即上一个进程遗留的幽灵行）。
 * STANDBY 直接跳过；切主时 loc_db 非空则标记已处理、不清。
 * 返回值：1=已处理完毕（已推送 / 无需推送）；0=仍待重试（角色不是 ACTIVE 或链路未就绪）。 */
int reg_db_clear_tick(reg_core_t *r);

#ifdef __cplusplus
}
#endif
#endif

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
