/* NSBC UDS 统一帧协议 — C 侧声明（REQ-DATA-SVC-002 P0）
 *
 * 传输层：双 AF_UNIX SOCK_DGRAM（Linux 可靠 datagram，无丢包无乱序）
 *   data_push.sock — 单向 C→Rust，承载 FT_DATA_PUSH（CDR/register/runtime/audit/session）
 *                    fire-and-forget，不等待 ACK（ring buffer 自身有 overflow 处理）
 *   data_cmd.sock  — 双向，承载 FT_HELLO/HELLO_ACK/CMD_REQ/CMD_RSP
 *                    CMD_REQ 阻塞等待 RSP（16 槽 cond_wait）
 *
 * 帧格式（与 web/src/uds_server.rs 完全对齐）：
 *   偏移  长度  字段
 *     0     1    magic         固定 0x01
 *     1     1    frame_type    0x1=HELLO  0x2=HELLO_ACK  0x3=CMD_REQ  0x4=CMD_RSP
 *                              0x5=PUSH    0x6=ACK         0x7=HB       0xF=ERR
 *     2     4    total_len     大端 NBO，整帧字节数（含 12B 固定头）
 *     6     4    ticket        大端 NBO，REQ→RSP 配对；PUSH/HELLO/HB 用 0
 *    10     1    flags         bit0=more_fragment  bit1=compressed  bit2-7=0
 *    11     1    rsvd          置 0
 *    12     N    payload       NBO JSON
 *
 * 固定头 = 12 字节。payload_len = total_len - 12。
 * datagram 天然消息边界，一帧就是一个 datagram — 无需帧重组，无需 half-frame 处理。
 */
#ifndef NSBC_UDS_CLIENT_H
#define NSBC_UDS_CLIENT_H

#include "nsbc_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- 协议常量 ---- */

#define NSBC_FRAME_MAGIC       0x01
#define NSBC_FRAME_HDR_LEN     12      /* magic(1)+type(1)+total_len(4)+ticket(4)+flags(1)+rsvd(1) */

/* datagram 安全上限：Linux SO_SNDBUF 默认 256KB，设 256KB 留 12B 头空间 */
#define NSBC_MAX_PAYLOAD       (256 * 1024)  /* 256KB payload → 256KB+12B ≈ 256KB 单 datagram */
#define NSBC_MAX_FRAME         (NSBC_FRAME_HDR_LEN + NSBC_MAX_PAYLOAD)

/* ---- 分片帧 (REQ-DATA-SVC-002 P0 扩展) ----
 * 大 payload（如 extensions.reload 12.6MB JSON）超过 MAX_PAYLOAD 时，
 * 拆成 N 片 × MAX_PAYLOAD 大小，每片独立 datagram，ticket 相同。
 *   flags.bit0 = more_fragment：1=还有后续片，0=最后一片
 *   flags.bit1 = compressed（预留，P1 MessagePack 压缩用）
 * 重组端：收到 bit0=1 累积；收到 bit0=0 得到完整 payload 后 dispatch。
 * 超时保护：超过 UDS_FRAG_TIMEOUT_MS 没收到后续片 → free + 丢弃。 */
#define UDS_FLG_MORE_FRAG   0x01    /* flags bit0: 还有后续分片 */
#define UDS_FLG_COMPRESSED  0x02    /* flags bit1: payload 已压缩（预留） */
#define UDS_FRAG_TIMEOUT_MS 3000    /* 分片重组超时阈值 */
#define UDS_FRAG_MAX_TOTAL  (64 * 1024 * 1024)  /* 重组 buffer 上限 64MB，防 OOM */

/* frame_type (1 字节) */
#define FT_HELLO          0x01
#define FT_HELLO_ACK      0x02
#define FT_CMD_REQ        0x03
#define FT_CMD_RSP        0x04
#define FT_DATA_PUSH      0x05    /* C→Web 事件推送（当前 data.sock 主用） */
#define FT_ACK            0x06
#define FT_HEARTBEAT      0x07
#define FT_ERROR          0x0F

/* 批量聚合配置 */
#define UDS_BATCH_MAX        100
#define UDS_BATCH_TIMEOUT_MS 2000
#define UDS_RECONNECT_BASE_MS 500
#define UDS_RECONNECT_MAX_MS 30000

/* ---- 生命周期 ---- */

int  uds_client_init(const char *sock_path);
int  uds_client_start(void);
void uds_client_stop(void);
void uds_client_shutdown(void);

/* ---- 推送 API ---- */
int uds_push(const char *kind, const char *json);   /* 通用：任意 kind（"cdr"/"billing_settle"/...）*/
int uds_send_cdr(const char *json);
int uds_send_register(const char *json);
int uds_send_runtime(const char *json);
int uds_send_audit(const char *json);
int uds_send_session(const char *json);
int uds_send_vad(const char *json);
int uds_flush_now(void);

/* 链路就绪查询：收到 nsbc-web HELLO_ACK 后返回 1，断链后回 0。
 * 用于冷启动一次性指令（如注册表启动清空）判断是否该重发。 */
int uds_client_link_up(void);

/* ---- 同步命令请求（Web DB 实时查询，S2）----
 * 发 FT_CMD_REQ + ticket，阻塞等待匹配 ticket 的 FT_CMD_RSP。
 *   cmd_json:  {"cmd":"ext.ha1","user":"1001","realm":"nsbc.local"}
 *   resp:      RSP payload（JSON 文本，NUL 结尾），如 {"ok":true,"ha1":".."}
 * 返回 NSBC_OK=收到 RSP；NSBC_ERR=未连接/发送失败/超时/并发槽满。
 * 线程安全；并发上限 UDS_REQ_SLOTS（16），超限立即失败不排队。
 * 注意：不得在持有 endpoints 分片锁等高频锁的路径里长阻塞调用。 */
int uds_request(const char *cmd_json, int timeout_ms,
                char *resp, size_t resp_cap);

/* REQ 并发等待槽数 */
#define UDS_REQ_SLOTS       16
#define UDS_REQ_TIMEOUT_MS  2000    /* uds_request 允许的上限超时 */

/* ---- 帧编码 ----
 * frame_type: FT_DATA_PUSH / FT_HELLO / FT_CMD_REQ / FT_CMD_RSP / ...
 * ticket:     REQ→RSP 配对 ID；PUSH/HELLO 用 0
 * flags:      UDS_FLG_MORE_FRAG / UDS_FLG_COMPRESSED / 0
 * payload:    JSON 文本（不含头部）
 * 返回: 实际编码字节数；失败 0
 */
size_t uds_encode_frame(uint8_t frame_type, uint32_t ticket, uint8_t flags,
                        const char *payload, size_t payload_len,
                        uint8_t *out, size_t out_sz);

/* ---- 分片发送 ----
 * payload 超过 MAX_PAYLOAD 时拆成多片发送，每片独立 datagram。
 * ticket 相同，前 N-1 片 flags|=UDS_FLG_MORE_FRAG。
 * send_lock 必须由调用者持有。 */
int uds_send_fragmented_locked(int fd, uint8_t frame_type, uint32_t ticket,
                               const char *payload, size_t payload_len);

static inline const char *uds_default_sock_path(void)
{
    /* base path — C 端从它派生 data_push.sock + data_cmd.sock */
    return "/var/run/nsbc/data.sock";
}

/* 从 base path 派生 push / cmd socket 路径。
 *   base = /var/run/nsbc/data.sock
 *   push = /var/run/nsbc/data_push.sock
 *   cmd  = /var/run/nsbc/data_cmd.sock
 * 实现简单：替换最后一个 '.' 为 '_push' / '_cmd'。
 * 如果 base path 不含 '.'（罕见），在末尾追加后缀。 */
static inline void uds_derive_paths(const char *base,
                                    char *push_out, size_t push_cap,
                                    char *cmd_out,  size_t cmd_cap)
{
    const char *dot = strrchr(base, '.');
    if (dot) {
        size_t prefix_len = (size_t)(dot - base);
        snprintf(push_out, push_cap, "%.*s_push.sock", (int)prefix_len, base);
        snprintf(cmd_out,  cmd_cap,  "%.*s_cmd.sock",  (int)prefix_len, base);
    } else {
        snprintf(push_out, push_cap, "%s_push.sock", base);
        snprintf(cmd_out,  cmd_cap,  "%s_cmd.sock",  base);
    }
}

#ifdef __cplusplus
}
#endif
#endif /* NSBC_UDS_CLIENT_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
