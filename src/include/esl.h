#ifndef NSBC_ESL_H
#define NSBC_ESL_H

/* 统一 ESL/MI Socket（Phase 2 增量 2026-10-15）
 *
 * 类 FreeSWITCH Event Socket Library 的统一双向控制 Socket。支持多客户端
 * 并发连接（UDS + TCP 多路复用），双工协议：
 *
 *   下行控制：客户端发 `api <cmd> <args>` → 同步返回 +OK/-ERR
 *   上行事件：客户端发 `event plain <classes>` 订阅 → 异步推送 Event-Name/JSON
 *
 * 事件总线：`nsbc_event_fire(name, json)` 遍历所有 ESL 连接，有订阅的直接 push。
 *
 * 命令注册：各模块 start 时调用 esl_register_cmd，统一查找执行。
 * 已有 cmd_registry 复用，新增哈希查找优化。
 *
 * 分层：oam（3）。
 *
 * 2026-12-31 启用版补充（FreeSWITCH 线协议 + 独立 I/O 线程）：
 *   - 线协议兼容标准 FreeSWITCH ESL SDK：连接即发 `Content-Type: auth/request\n\n`；
 *     `api` 返回 `Content-Type: api/response` + `Content-Length` 帧；`bgapi` 立即返回
 *     `+OK Job-UUID: ...` 并异步向本连接推送 `BACKGROUND_JOB` 事件。
 *   - 线程模型：专用 ESL reactor I/O 线程独占所有连接与 socket 读写，命令在 4 线程
 *     worker 池内通过 oam_exec_line 执行，跨线程事件走有界 MPSC 队列 + eventfd。
 *   - 事件订阅：`event plain` / `event json` 支持任意事件名（大小写不敏感）与 `ALL`，
 *     不再受旧 8 类位图限制；推荐订阅 `CALL_INCOMING CALL_ANSWERED CALL_END SESSION_CREATE SESSION_ANSWER SESSION_END CDR` 或 `ALL`。
 *   - FreeSWITCH 风格通道事件（b2bua.c 直接 ctx->esl_event_fire 推送）：`CHANNEL_CREATE`
 *     （起呼）/`CHANNEL_ANSWER`（接通）/`CHANNEL_BRIDGE`（两腿桥接）/`CHANNEL_HANGUP`（挂机），
 *     头名对齐 FS（Unique-ID / Other-Leg-Unique-ID / Caller-Caller-ID-Number /
 *     Caller-Destination-Number / Channel-State / Hangup-Cause / variable_a_leg_number ...）；
 *     `PLAYBACK_START` / `PLAYBACK_STOP` 由 playback_engine 推送。
 *   - `esl_start` 的 `reactor`/`reg` 参数保留兼容不再使用（内部自建 reactor，命令经 oam_exec_line）。
 */

#include "nsbc_common.h"
#include "cmd_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 配置                                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    /* UDS 路径；空/"off"/"none" 则禁用。默认 /var/run/nsbc/esl.sock（0600，本机 root/euid 免认证） */
    const char *uds_path;
    /* TCP 监听地址；空/"off"/"none" 或 password 为空则禁用。默认 127.0.0.1:8021 */
    const char *tcp_addr;
    /* 最大并发连接数（<=0 取默认 64） */
    int max_clients;
    /* L1 认证口令（TCP 必填：为空时 TCP 不启动；UDS 0600 本机 root/euid 免认证） */
    const char *password;
    /* TCP 源地址准入列表（与密码构成双因子；仅作用于 TCP，UDS 不受影响）。
     * 逗号/空格分隔的 CIDR 或裸 IP，IPv4/IPv6 混配，如
     * "10.0.0.0/8,192.168.1.0/24,2001:db8::/32"。
     * NULL / 空串 → 内置默认仅放行本机回环 + RFC1918 私网 + IPv6 回环/ULA/链路本地
     * （见 esl_server.c ESL_DEFAULT_ALLOW_CIDRS）；全部条目非法时同样回退默认。
     * 显式 "any" / "*" / "all" → 放行任意源（不推荐，仅测试用，启动会打 WARN）。 */
    const char *allow_ips;
} esl_cfg_t;

/* ------------------------------------------------------------------ */
/* 模块生命周期（由 oam_module 装配）                                   */
/* ------------------------------------------------------------------ */

nsbc_rc_t esl_start(void *reactor, const esl_cfg_t *cfg, cmd_reg_t *reg);
void esl_stop(void);

/* ------------------------------------------------------------------ */
/* 事件总线                                                             */
/* ------------------------------------------------------------------ */

/* 事件分类位图（按位订阅） */
#define ESL_EVT_CDR           (1u << 0)
#define ESL_EVT_CHANNEL_STATE (1u << 1)
#define ESL_EVT_SIP_REGISTERED (1u << 2)
#define ESL_EVT_SIP_UNREGISTERED (1u << 3)
#define ESL_EVT_CONFIG_CHANGED (1u << 4)
#define ESL_EVT_PLAYBACK_START (1u << 5)
#define ESL_EVT_PLAYBACK_STOP  (1u << 6)
#define ESL_EVT_HANGUP         (1u << 7)
/* ... 后续扩展，最多 31 类 */

/* 名称到位图的映射查找（"CDR" → ESL_EVT_CDR），订阅命令用 */
uint32_t esl_event_class_from_name(const char *name);
const char *esl_event_class_to_name(uint32_t bit);

/* 发布事件。遍历所有 ESL 连接，订阅的直接推送。
 * 非阻塞：某个连接 write 失败只断开那个，不影响其他。 */
void esl_event_fire(const char *name, const char *json_body, size_t json_len);

/* Phase 4: 绑定 event_handler_register 通配订阅 "*"
 * 绑定后，内核所有 event_handler_trigger 事件自动推给 ESL 客户端。
 * 不绑定则 ESL 只能收到 ctx->esl_event_fire 直接调用的事件（CDR/PLAYBACK 等）。*/
int  esl_bind_event_bus(void);
void esl_unbind_event_bus(void);

/* ------------------------------------------------------------------ */
/* 便捷命令注册                                                         */
/* ------------------------------------------------------------------ */

/* 直接调 cmd_registry 的便捷封装，oam_module init 时用 */
int esl_register_cmd(struct cmd_reg *reg, const cmd_desc_t *desc);

/* ------------------------------------------------------------------ */
/* 查询                                                                */
/* ------------------------------------------------------------------ */

int esl_client_count(void);         /* 当前连接数 */
uint64_t esl_event_total_fired(void); /* 累计 fire 次数 */
uint64_t esl_api_total_calls(void);   /* 累计 api 调用次数 */

#ifdef __cplusplus
}
#endif

#endif /* NSBC_ESL_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
