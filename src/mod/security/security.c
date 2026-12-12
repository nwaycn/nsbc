/* security.c — Phase 2 新建：CIDR 黑名单 + 自注册 b2b_register_hook
 *
 * 背景：dialplan.c/signaling.c 的 CIDR 拒绝逻辑是硬编码 rule 级过滤，
 * Phase 2 独立成 security 模块——在 b2b_register_hook 链最前置位置
 * 拦截 REGISTER，命中黑名单 → PERM_DENIED（silent drop，黑产扫描者
 * 连 401 challenge 都收不到）。
 *
 * 架构：
 *   security_init → b2b_register_hook_add(sec_reg_cb, &g_cfg)
 *   security_fini → b2b_register_hook_rm(sec_reg_cb, &g_cfg)
 *
 * CIDR 匹配：当前简化骨架（security_check_ip 只做字符串比较预留位），
 * 生产应引入 libcidr 做标准 CIDR 前缀匹配；libcidr 是 BSD-licensed 单文件。
 *
 * 2026-10-18：《nsbc安全管理当前状况》第二部分 —— 统一静态黑名单
 * （IP CIDR + UA）。security_blacklist_check() 为 INVITE/REGISTER/OPTIONS
 * 共用检查点；数据源 web.db security_blacklist 表（Web 安全中心管理），
 * 经 `security.blacklist.reload <json>` 全量原子替换；YAML 仅作启动种子。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* strcasestr（UA 大小写不敏感子串匹配） */
#endif
#include "security.h"
#include "module.h"
#include "app_ctx.h"        /* struct nsbc_ctx + ctx->cfg */
#include "b2bua.h"          /* b2b_register_hook_add/rm + b2b_guard_hook_add/rm */
#include "cfg.h"            /* cfg_get_bool/int/str — security.* 配置加载 */
#include "cmd_registry.h"   /* cmd_register / cmd_desc_t / cmd_ctx_t（OAM 命令） */
#include "obs.h"            /* obs_control_get_cmd_reg */
#include "log.h"
#include "sip_msg.h"        /* sip_hdr_get / SIP_H_USER_AGENT（REGISTER 入口取 UA） */

/* signaling.c：WS 桥的 AF_UNSPEC src（hidden ws_conn*）→ 真实对端 sockaddr。
 * WS/WSS 入向围栏必须用真实客户端 IP，否则 allow CIDR 维度恒 miss → 静默丢弃。 */
extern int sig_ws_src_real_sa(const nsbc_sa_t *src, nsbc_sa_t *out);

#include <cjson/cJSON.h>    /* security.blacklist.reload <json> 解析 */
#include <arpa/inet.h>
#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>          /* va_list — yaml_replace_key */
#include <unistd.h>
#include <limits.h>          /* PATH_MAX */
#include <fcntl.h>           /* open */
#include <sys/stat.h>        /* fstat */
#include <errno.h>

/* ---- 前向声明：封禁表核心（sec_reg_cb 先于定义使用） ---- */

/* ban_reason 位掩码：区分封禁原因 → reactor 层前置检查可选择性跳过
 * INVITE flood 封禁（CGNAT 场景下不能把同一出口 IP 的 REGISTER 也封了）。
 * 必须在 sec_reg_cb（L1315）之前定义，因为 REGISTER 路径直接引用。 */
#define BAN_REASON_INV_FLOOD  0x01   /* INVITE 频率超阈值（ratelimit_invites_active） */
#define BAN_REASON_AUTH_FAIL  0x02   /* REGISTER digest auth fail 超阈值 */
#define BAN_REASON_REG_REQ    0x04   /* REGISTER 请求频率超阈值（ratelimit_registrations） */
#define BAN_REASON_INV_REQ    0x08   /* 被动：INVITE/REGISTER txn slab 分配失败计数 */
#define BAN_REASON_MANUAL     0x10   /* 运维手动 ban（security.ban.add / Web 一键封） */
#define BAN_REASON_ALL        0x1F   /* 所有 ban 原因（0x01|0x02|0x04|0x08|0x10） */

static int  ban_is_private_ip(const char *ip_str); /* 私网/loopback — 跳过 auto-ban */
static int  ban_is_banned(const char *ip, int allow_reasons);
static int  ban_note_fail(const char *ip);
static int  ban_note_reg_req(const char *ip);
static int  ban_note_inv_count(const char *ip); /* 主动：per-IP 新 INVITE 频率计数 */
static uint32_t ban_duration_for_strikes(uint32_t base_s, int strikes, uint32_t max_s);

/* ---- helper：IP 在 allowlist 里？（GeoIP CN 白名单命中 → 可信来源）----
 * 用于两处：
 *   1. security_is_blocked：reactor 收包层前置
 *   2. ban producer（guard_notify / registrar auth fail 累加）
 * allowlist 命中 → 整个 auto-ban 路径跳过（可信 IP 不会被动态封禁）。
 * 未配置 allowlist（g_allow_cidr_n==0）→ 返回 0（不跳过）。 */
static int ip_in_allowlist(const char *ip_str);
static int ip_in_deny_cidr(const char *ip_str);
static int  security_cfg_save_yaml(void);          /* REQ-EXT-API-005 前向声明 */

/* === 全局配置（init 时从 YAML 加载；简化骨架：默认全 0）=== */
static security_cfg_t g_cfg;

/* REQ-EXT-API-005: 主配置 YAML 路径（security_set_yaml_path 注入；
 * security_blacklist.reload 成功后把 fail2ban/fence 参数写回这里） */
static char g_yaml_path[PATH_MAX] = {0};

/* ==================================================================
 * Phase 4: 纯 C IPv4 CIDR 前缀匹配（替代 libcidr 重依赖）
 *
 * 算法：
 *   1. parse_cidr("10.0.0.0/24", &net, &prefix) → net=0x0000000A(hbo), prefix=24
 *   2. ipv4_to_uint32("10.0.0.5", &ip) → ip=0x0500000A(hbo)
 *   3. mask = ~0U << (32 - prefix)   (prefix=0 时 mask=0 匹配所有)
 *   4. (ip & mask) == (net & mask) → 命中
 * ==================================================================*/

/* 把 "a.b.c.d" 转成 uint32_t（**主机字节序 hbo**）
 * inet_pton(AF_INET) 把 4 字节按网络序塞进 struct in_addr.s_addr，
 * 但后续 CIDR 掩码/私网段比较都是在主机序上做 —— 必须 ntohl 转一下。
 *
 * little-endian (x86/ARM 云服务器):
 *   inet_pton("10.0.0.25") → s_addr bytes = [0x0a,0x00,0x00,0x19]
 *   memcpy 到 uint32_t → 0x1900000a（主机上是反的！这是之前私网判断全错的根因）
 *   必须 ntohl → 0x0a000019 → 主机序才能做 (ip & 0xff) == 10 这种比较 */
static int ipv4_to_uint32(const char *ip_str, uint32_t *out)
{
    if (!ip_str || !out) return -1;
    struct in_addr a;
    if (inet_pton(AF_INET, ip_str, &a) != 1) return -1;
    *out = (uint32_t)ntohl(a.s_addr);  /* ★ 主机字节序！之前漏了 ntohl，私网判断全错 */
    return 0;
}

/* 解析 CIDR 字符串 "a.b.c.d/prefix"
 * prefix 缺省时默认 32（精确匹配该 IP）
 * 返回 0=OK, -1=格式错 */
static int parse_cidr(const char *cidr_str, uint32_t *out_net, int *out_prefix)
{
    if (!cidr_str || !out_net || !out_prefix) return -1;

    char buf[INET_ADDRSTRLEN + 16];  /* CIDR 串：最大 "255.255.255.255/32" = 18 字节 */
    snprintf(buf, sizeof(buf), "%s", cidr_str);

    /* trim 前后空格 */
    char *start = buf;
    while (*start == ' ' || *start == '\t') start++;
    size_t len = strlen(start);
    while (len > 0 && (start[len-1] == ' ' || start[len-1] == '\t')) {
        start[--len] = '\0';
    }
    if (!start[0]) return -1;

    /* 找 '/' */
    char *slash = strchr(start, '/');
    char ip_part[INET_ADDRSTRLEN];
    int prefix;

    if (slash) {
        size_t ip_len = (size_t)(slash - start);
        if (ip_len >= sizeof(ip_part)) return -1;
        memcpy(ip_part, start, ip_len);
        ip_part[ip_len] = '\0';
        /* prefix 部分必须全是数字（atoi("24abc")=24 被接受，防御性修掉） */
        const char *p = slash + 1;
        if (!*p) return -1;
        int prefix_val = 0;
        while (*p) {
            if (*p < '0' || *p > '9') return -1;
            prefix_val = prefix_val * 10 + (*p - '0');
            if (prefix_val > 32) return -1;  /* 提前溢出检测 */
            p++;
        }
        prefix = prefix_val;
    } else {
        snprintf(ip_part, sizeof(ip_part), "%s", start);
        prefix = 32;  /* 默认：单 IP 精确匹配 */
    }

    if (prefix < 0 || prefix > 32) return -1;
    if (ipv4_to_uint32(ip_part, out_net) != 0) return -1;

    *out_prefix = prefix;
    return 0;
}

/* CIDR 前缀匹配（主机序 uint32_t — ipv4_to_uint32 返回 ntohl 后 big-endian 值）：
 * ntohl 后 ip 的高位 = IP 的第 1 个 octet，所以 CIDR mask 用标准写法 << (32-prefix)。
 * 例：10.0.0.0/24 → net=0x0a000000, mask=0xffffff00（高 24 位 1，匹配前 24 位）。
 * 跨架构（LE/BE）安全，因为 ntohl 统一了语义。 */
static int cidr_match(uint32_t ip, uint32_t net, int prefix)
{
    uint32_t mask = (prefix == 0) ? 0U : (~0U << (32 - prefix));
    return (ip & mask) == (net & mask);
}

/* === security_check_ip — Phase 4 升级为标准 CIDR 前缀匹配 ===
 * 纯 C 实现，不依赖 libcidr，几十行代码搞定生产级 IPv4 CIDR 匹配。
 * 返回 0=未命中，1=命中黑名单，-1=CIDR 格式错（告警但不阻断）。*/
int security_check_ip(const char *ip, const security_cfg_t *cfg)
{
    if (!ip || !cfg) return 0;
    if (!cfg->blacklist_cidrs[0]) return 0;

    /* 先把查询 IP 转成 uint32_t */
    uint32_t ip_uint;
    if (ipv4_to_uint32(ip, &ip_uint) != 0) {
        log_debug("security", "ip '%s' is not valid IPv4, skip CIDR check", ip);
        return 0;
    }

    /* 按逗号分隔遍历每个 CIDR 条目 */
    char cidrs[1024];  /* 复制一份避免修改 cfg 常量 */
    snprintf(cidrs, sizeof(cidrs), "%s", cfg->blacklist_cidrs);

    char *saveptr = NULL;
    char *token = strtok_r(cidrs, ",", &saveptr);
    while (token) {
        uint32_t net;
        int prefix;
        if (parse_cidr(token, &net, &prefix) == 0) {
            if (cidr_match(ip_uint, net, prefix)) {
                log_notice("security", "ip '%s' hit blacklist CIDR '%s' (prefix=%d)",
                           ip, token, prefix);
                return 1;
            }
        } else {
            log_warn("security", "invalid CIDR entry '%s' in blacklist (skipped)", token);
        }
        token = strtok_r(NULL, ",", &saveptr);
    }
    return 0;
}

/* === 从 nsbc_sa_t 提取 IP 字符串（signaling.c 同款模式）=== */
static void sa_to_ip_str(const nsbc_sa_t *sa, char *out, size_t outsz)
{
    if (!sa || !out || outsz < INET6_ADDRSTRLEN) return;
    const struct sockaddr *s = (const struct sockaddr *)sa;
    if (s->sa_family == AF_INET) {
        inet_ntop(AF_INET, &((const struct sockaddr_in *)s)->sin_addr, out, outsz);
    } else if (s->sa_family == AF_INET6) {
        inet_ntop(AF_INET6, &((const struct sockaddr_in6 *)s)->sin6_addr, out, outsz);
    }
    /* AF_UNSPEC → out 保持空串 */
}

/* ==================================================================
 * 统一静态黑名单（IP CIDR + UA）——《nsbc安全管理当前状况》第二部分
 *
 * 数据流：Web 安全中心（web.db security_blacklist 表）→ control.sock
 * `security.blacklist.reload <json>` → 本表全量原子替换（wrlock）。
 * YAML security.blacklist_cidrs / security.ua_blacklist 仅在 init 时
 * 种子加载一次（Web 未连接期间的 fallback；Web 推送后以数据库为准）。
 *
 * 热路径：SIP 每包（INVITE/REGISTER/OPTIONS）→ security_blacklist_check
 * 读锁遍历。表空时零成本快路径直接返回；持锁内只做内存匹配，禁止 IO。
 * ==================================================================*/

#define BL_CIDR_MAX     16384  /* CIDR 规则容量：覆盖 spamhaus DROP(~12K) + CN(~7K) + 国内运营商(~3K) 叠加
                                * 内存：deny + allow 全局表 = 2 × 16384 × ~224B ≈ 7MB（静态全局，不在栈上）
                                * 函数内临时数组改为 calloc（见 bl_seed_from_cfg / security_geoip_load_file）*/
#define BL_UA_MAX       128    /* UA 规则容量（NIP 60+ 默认种子扩容） */
#define BL_PREFIX_MAX   128    /* 号码前缀规则容量（called/caller 各 64） */
#define BL_VAL_MAX      128    /* value / UA pattern 长度上限（与 Web 校验对齐） */
#define BL_COMMENT_MAX  64

/* 规则 kind：0=deny（黑名单，命中即丢）/ 1=allow（白名单，命中才放）
 * allowlist 语义：配了 allow 的规则后，只有命中 allow 的才放行；
 * 未命中 allow 的一律丢（等效 NIP "允许设备：FreeSWITCH*" 模式）。 */
#define BL_KIND_DENY   0
#define BL_KIND_ALLOW  1

typedef struct {
    int      family;                    /* AF_INET / AF_INET6 */
    uint32_t net[4];                    /* 网络地址（host 序 4 字） */
    int      prefix;                    /* 0..32（v4）/ 0..128（v6） */
    uint8_t  enabled;
    char     value[BL_VAL_MAX];         /* 原始 CIDR 串（OAM 展示/日志） */
    char     comment[BL_COMMENT_MAX];
} bl_cidr_t;

typedef struct {
    char     pattern[BL_VAL_MAX];       /* 大小写不敏感子串 */
    uint8_t  enabled;
    char     comment[BL_COMMENT_MAX];
} bl_ua_t;

/* 号码前缀规则（called_prefix = 被叫前缀，caller_prefix = 主叫前缀）。
 * 匹配模式："100*"→100 开头；"100"→精确；"*"→所有；"900*"→900 开头。
 * 空串 / "*" 前缀不进规则（空串默认不匹配，防误杀）。 */
typedef struct {
    char     prefix[BL_VAL_MAX];        /* 如 "100*" / "900" / "*" */
    uint8_t  enabled;
    char     comment[BL_COMMENT_MAX];
} bl_prefix_t;

/* deny + allow 两套独立表（原子替换：wrlock 换指针时整表 memcpy 一次完成） */
static bl_cidr_t  g_deny_cidr[BL_CIDR_MAX];
static int        g_deny_cidr_n;
static bl_ua_t    g_deny_ua[BL_UA_MAX];
static int        g_deny_ua_n;
static bl_prefix_t g_deny_called[BL_PREFIX_MAX];
static int        g_deny_called_n;
static bl_prefix_t g_deny_caller[BL_PREFIX_MAX];
static int        g_deny_caller_n;

static bl_cidr_t  g_allow_cidr[BL_CIDR_MAX];
static int        g_allow_cidr_n;
static bl_ua_t    g_allow_ua[BL_UA_MAX];
static int        g_allow_ua_n;
static bl_prefix_t g_allow_called[BL_PREFIX_MAX];
static int        g_allow_called_n;
static bl_prefix_t g_allow_caller[BL_PREFIX_MAX];
static int        g_allow_caller_n;

static pthread_rwlock_t g_bl_rwlock = PTHREAD_RWLOCK_INITIALIZER;

/* fence_mode / method_blocked：gcc atomic 内置，热路径零锁 */
static int      g_fence_mode = 1;    /* 1=security（默认完整检查） */
static uint32_t g_method_blocked = 0; /* 默认空（禁 method 由 Web 配） */

/* 解析 CIDR（v4/v6，"a.b.c.d[/p]" / "x::y[/p]"）。
 * 缺省 prefix：v4=32 / v6=128（单 IP 精确匹配）。
 * prefix 段必须是纯数字（防 "10.0.0.0/abc"→atoi=0 匹配全网的误杀）。
 * 返回 0=OK，-1=格式错。 */
static int bl_parse_cidr(const char *str, int *out_fam,
                         uint32_t net[4], int *out_prefix)
{
    if (!str || !out_fam || !net || !out_prefix) return -1;

    char buf[BL_VAL_MAX + 8];
    snprintf(buf, sizeof(buf), "%s", str);
    char *s = buf;
    while (*s == ' ' || *s == '\t') s++;
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == ' ' || s[len - 1] == '\t'))
        s[--len] = '\0';
    if (!len || len >= BL_VAL_MAX) return -1;

    char ip_part[BL_VAL_MAX];
    int prefix = -1;
    char *slash = strchr(s, '/');
    if (slash) {
        size_t il = (size_t)(slash - s);
        if (il == 0) return -1;
        memcpy(ip_part, s, il);
        ip_part[il] = '\0';
        const char *p = slash + 1;
        if (!*p) return -1;
        for (const char *q = p; *q; ++q)
            if (*q < '0' || *q > '9') return -1;
        prefix = atoi(p);
    } else {
        snprintf(ip_part, sizeof(ip_part), "%s", s);
    }

    struct in_addr a4;
    if (inet_pton(AF_INET, ip_part, &a4) == 1) {
        uint32_t h;
        memcpy(&h, &a4.s_addr, 4);
        net[0] = ntohl(h);
        net[1] = net[2] = net[3] = 0;
        if (prefix < 0) prefix = 32;
        if (prefix > 32) return -1;
        *out_fam = AF_INET;
        *out_prefix = prefix;
        return 0;
    }

    struct in6_addr a6;
    if (inet_pton(AF_INET6, ip_part, &a6) == 1) {
        const unsigned char *b = a6.s6_addr;
        for (int i = 0; i < 4; ++i)
            net[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                   | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
        if (prefix < 0) prefix = 128;
        if (prefix > 128) return -1;
        *out_fam = AF_INET6;
        *out_prefix = prefix;
        return 0;
    }
    return -1;
}

/* 前缀位运算匹配（文档 §2 建议）：
 *   v4: (ip & mask) == (net & mask)，mask = ~0U << (32 - prefix)
 *   v6: 逐 32 位字，bits = prefix - i*32 决定该字掩码
 * IPv4-mapped IPv6（::ffff:x.x.x.x）先还原成 IPv4 再匹配（文档 §7）。
 * prefix=0 → mask=0 → 匹配所有地址。
 *
 * REQ-PERF-CIDR-001：本函数现被快索引（bl_index_find_v4/v6）替代，
 * 热路径不再调用。保留给 debug / 未来可能的精确单条匹配场景。 */
static int __attribute__((unused)) bl_ip_match(const struct sockaddr *sa, const bl_cidr_t *r)
{
    if (!sa || !r || !r->enabled) return 0;

    int fam = sa->sa_family;
    uint32_t ip[4] = {0, 0, 0, 0};

    if (fam == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)sa;
        const unsigned char *b = s6->sin6_addr.s6_addr;
        static const unsigned char zero10[10] = {0};
        if (memcmp(b, zero10, 10) == 0 && b[10] == 0xff && b[11] == 0xff) {
            /* IPv4-mapped：还原 IPv4（host 序） */
            fam = AF_INET;
            ip[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16)
                  | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
        } else {
            for (int i = 0; i < 4; ++i)
                ip[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                      | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
        }
    } else if (fam == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)sa;
        uint32_t h;
        memcpy(&h, &s4->sin_addr.s_addr, 4);
        ip[0] = ntohl(h);
    } else {
        return 0;   /* AF_UNSPEC（WS 桥等）→ 只交给 UA 检查 */
    }

    if (fam == AF_INET && r->family == AF_INET) {
        uint32_t mask = (r->prefix <= 0) ? 0u
                      : (r->prefix >= 32) ? 0xffffffffu
                      : (~0u << (32 - r->prefix));
        return (ip[0] & mask) == (r->net[0] & mask);
    }
    if (fam == AF_INET6 && r->family == AF_INET6) {
        for (int i = 0; i < 4; ++i) {
            int bits = r->prefix - i * 32;
            uint32_t mask = (bits <= 0) ? 0u
                          : (bits >= 32) ? 0xffffffffu
                          : (~0u << (32 - bits));
            if ((ip[i] & mask) != (r->net[i] & mask))
                return 0;
        }
        return 1;
    }
    return 0;   /* v4 地址 vs v6 规则（或反之）不匹配 */
}

/* ======================================================================
 * REQ-PERF-CIDR-001：CIDR 快索引 — prefix 分桶 + 每桶排序 + 二分查找
 *
 * 瓶颈根因：g_deny_cidr[] / g_allow_cidr[] 线性遍历 O(N)
 *   CN 白名单(~7K) + spamhaus DROP(~12K) = 19K 条 → 每 INVITE 最坏 19K 次比较
 *   + rwlock_rdlock 锁竞争 → reactor 被卡死。
 *
 * 优化：
 *   1. IPv4 prefix 只有 0..32 共 33 种可能 → 分成 33 个桶
 *   2. 每个桶内按 network 排序 → 二分查找
 *   3. 从长前缀往短前缀查（精确 prefix=32 先命中最快）
 *
 * 成本对比（19K 条）：
 *   旧：O(N) = 19,000 次 bl_ip_match ≈ 380,000 条指令 + rwlock
 *   新：最坏 33 次二分 × log2(N/桶) ≈ 495 次整数比较 ≈ 495 条指令
 *   → 快 ~800×，热路径彻底无锁（atomic 指针替换）。
 * ======================================================================*/

/* prefix 桶：每个 prefix 长度一个桶，桶内 ptrs 按 network 排序 */
typedef struct {
    bl_cidr_t *ptrs[BL_CIDR_MAX];  /* 指向 g_deny_cidr 或 g_allow_cidr */
    int        n;
} bl_prefix_bucket_t;

typedef struct {
    bl_prefix_bucket_t v4[33];    /* IPv4 prefix 0..32 */
    bl_prefix_bucket_t v6[129];   /* IPv6 prefix 0..128 */
    int                n_total;
} bl_fast_index_t;

static bl_fast_index_t  g_deny_index;    /* deny CIDR 快索引 */
static bl_fast_index_t  g_allow_index;   /* allow CIDR 快索引 */
static pthread_mutex_t  g_index_lock = PTHREAD_MUTEX_INITIALIZER;  /* 构建索引时独占 */

/* qsort cmp：按 network 字典序（host-order，直接数值比较）
 * v4 只用 net[0]，v6 逐字比较 net[0..3] */
static int bl_cmp_v4(const void *a, const void *b)
{
    bl_cidr_t *ra = *(bl_cidr_t *const *)a;
    bl_cidr_t *rb = *(bl_cidr_t *const *)b;
    if (ra->net[0] < rb->net[0]) return -1;
    if (ra->net[0] > rb->net[0]) return  1;
    return 0;
}
static int bl_cmp_v6(const void *a, const void *b)
{
    bl_cidr_t *ra = *(bl_cidr_t *const *)a;
    bl_cidr_t *rb = *(bl_cidr_t *const *)b;
    for (int i = 0; i < 4; ++i) {
        if (ra->net[i] < rb->net[i]) return -1;
        if (ra->net[i] > rb->net[i]) return  1;
    }
    return 0;
}

/* 从 src_array[0..n] 构建索引。调用者持 g_index_lock。
 * 构建时跳过 enabled==0 条目。所有桶先 memset 清零。 */
static void bl_build_fast_index(bl_fast_index_t *idx,
                                bl_cidr_t *src_array, int n)
{
    memset(idx, 0, sizeof(*idx));
    for (int i = 0; i < n; ++i) {
        bl_cidr_t *r = &src_array[i];
        if (!r->enabled) continue;
        if (r->family == AF_INET && r->prefix >= 0 && r->prefix <= 32) {
            bl_prefix_bucket_t *b = &idx->v4[r->prefix];
            if (b->n < BL_CIDR_MAX) b->ptrs[b->n++] = r;
        } else if (r->family == AF_INET6 && r->prefix >= 0 && r->prefix <= 128) {
            bl_prefix_bucket_t *b = &idx->v6[r->prefix];
            if (b->n < BL_CIDR_MAX) b->ptrs[b->n++] = r;
        }
    }
    /* 桶内排序 — v4 33 个桶 + v6 129 个桶，每个桶最多几百条，qsort 极快 */
    for (int pfx = 0; pfx <= 32; ++pfx)
        if (idx->v4[pfx].n > 1)
            qsort(idx->v4[pfx].ptrs, idx->v4[pfx].n,
                  sizeof(bl_cidr_t *), bl_cmp_v4);
    for (int pfx = 0; pfx <= 128; ++pfx)
        if (idx->v6[pfx].n > 1)
            qsort(idx->v6[pfx].ptrs, idx->v6[pfx].n,
                  sizeof(bl_cidr_t *), bl_cmp_v6);
    idx->n_total = n;
}

/* IPv4 快查找：从长 prefix 往短 prefix 逐个桶二分
 * ip_host: host-order IPv4（同 bl_ip_match 的 ip[0]）
 * 返回 1=命中，0=未命中 */
static int bl_index_find_v4(const bl_fast_index_t *idx, uint32_t ip_host)
{
    for (int pfx = 32; pfx >= 0; --pfx) {
        const bl_prefix_bucket_t *b = &idx->v4[pfx];
        if (b->n == 0) continue;
        uint32_t mask = (pfx >= 32) ? 0xffffffffu
                       : (pfx <= 0) ? 0u
                       : (~0u << (32 - pfx));
        uint32_t target = ip_host & mask;
        /* 二分：桶内按 net[0] 升序，找 == target 的条目 */
        int lo = 0, hi = b->n - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            uint32_t bucket_net = b->ptrs[mid]->net[0];
            if (bucket_net == target) return 1;
            if (bucket_net < target)  lo = mid + 1;
            else                      hi = mid - 1;
        }
    }
    return 0;
}

/* IPv6 快查找：逐 prefix 桶二分
 * ip_host[4]: host-order IPv6 四个 32-bit 字 */
static int bl_index_find_v6(const bl_fast_index_t *idx, const uint32_t ip_host[4])
{
    for (int pfx = 128; pfx >= 0; --pfx) {
        const bl_prefix_bucket_t *b = &idx->v6[pfx];
        if (b->n == 0) continue;
        /* 计算 target：ip_host 高 pfx 位（分 32-bit 字处理） */
        uint32_t target[4] = {0, 0, 0, 0};
        int bits_left = pfx;
        for (int i = 0; i < 4 && bits_left > 0; ++i) {
            uint32_t mask = (bits_left >= 32) ? 0xffffffffu
                           : (bits_left <= 0) ? 0u
                           : (~0u << (32 - bits_left));
            target[i] = ip_host[i] & mask;
            bits_left -= 32;
        }
        /* 二分：桶内按 net[] 字典序 */
        int lo = 0, hi = b->n - 1;
        while (lo <= hi) {
            int mid = (lo + hi) >> 1;
            bl_cidr_t *r = b->ptrs[mid];
            int cmp = 0;
            for (int i = 0; i < 4 && cmp == 0; ++i) {
                if (r->net[i] < target[i]) cmp = -1;
                else if (r->net[i] > target[i]) cmp = 1;
            }
            if (cmp == 0) return 1;
            if (cmp < 0)  lo = mid + 1;
            else          hi = mid - 1;
        }
    }
    return 0;
}

/* 一次性重建 deny + allow 两个索引（热路径不拿 rwlock 查 CIDR，
 * 构建时用独立的 g_index_lock，与 UA/号码前缀的 rwlock 解耦） */
static void bl_rebuild_indexes_locked(void)
{
    pthread_mutex_lock(&g_index_lock);
    bl_build_fast_index(&g_deny_index,  g_deny_cidr,  g_deny_cidr_n);
    bl_build_fast_index(&g_allow_index, g_allow_cidr, g_allow_cidr_n);
    pthread_mutex_unlock(&g_index_lock);
}

/* UA 大小写不敏感子串匹配（文档 §2/§7：UA 为空不命中，防误杀） */
static int bl_ua_match(const char *ua, const bl_ua_t *r)
{
    if (!ua || !ua[0] || !r || !r->enabled || !r->pattern[0])
        return 0;
    return strcasestr(ua, r->pattern) != NULL;
}

/* 号码前缀匹配（NIP 号码围栏）。三种模式：
 *   "*" / ""      → 不做规则（空规则跳过，调用方已过滤）
 *   "xxx"         → 精确匹配（pattern 无 '*' 后缀）
 *   "xxx*"        → 前缀匹配（去掉尾部 '*' 后匹配开头）
 * value 为空 → 不命中（防误杀）。大小写不敏感（号码不含字母，无影响）。 */
static int bl_prefix_match(const char *value, const bl_prefix_t *r)
{
    if (!value || !value[0] || !r || !r->enabled || !r->prefix[0])
        return 0;
    const char *p = r->prefix;
    size_t pl = strlen(p);
    int is_prefix = (pl >= 2 && p[pl - 1] == '*');
    if (is_prefix) {
        pl--;
        if (pl == 0) return 0;  /* 只有 "*" 无效 */
        while (pl > 0 && p[pl - 1] == '*') --pl;  /* "***" → 只剩 "*"，无效 */
        if (pl == 0) return 0;
    }
    /* 空 pattern（去掉 '*' 后）→ 无效 */
    if (pl == 0) return 0;
    size_t vl = strlen(value);
    if (is_prefix) {
        if (vl < pl) return 0;
        return strncmp(value, p, pl) == 0;
    }
    return vl == pl && strcmp(value, p) == 0;
}

/* === NIP Phase 5：完整围栏检查 === */

/* 号码前缀 + allowlist + method 禁用 —— 完整围栏流程。
 * 入参 ctx 必须填充 src / ua / method / caller / callee；
 * 输出 ctx->hit：BLACKLIST_OK 放行，其他 = 命中类型。
 *
 * 优先级（与 NIP 三层围栏一致）：
 *   1. fence_mode=0 → 直接 OK（硬件处理，跳过所有软件检查）
 *   2. method_blocked → BLACKLIST_METHOD（O(1) 位图）
 *   3. deny 表：IP / UA / called / caller 任一命中 → 返回
 *   4. allow 表：同维度 allow 配了但 value 为空 → DENIED_ALLOW
 *                有 allow 但无匹配 → DENIED_ALLOW
 *   5. 全部通过 → OK
 *
 * 持锁内只做内存匹配；锁外不允许 IO（日志是采样的，安全）。 */
void security_check_fence(security_fence_ctx_t *ctx)
{
    if (!ctx) return;

    /* fence_mode 性能模式 → 硬件处理，全关 */
    if (__atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED) == 0) {
        ctx->hit = BLACKLIST_OK;
        return;
    }

    /* method 禁用位图（O(1)，比读锁还快） */
    if (ctx->method > SIP_M_UNKNOWN && ctx->method < SIP_M_MESSAGE + 1) {
        uint32_t mask = (1u << ((uint32_t)ctx->method - 1u));
        if ((__atomic_load_n(&g_method_blocked, __ATOMIC_RELAXED) & mask) != 0) {
            ctx->hit = BLACKLIST_METHOD;
            return;
        }
    }

    /* === REQ-PERF-CIDR-001：deny CIDR 快索引查找（无锁！）
     * 原线性遍历 O(N) — CN(~7K) + spamhaus(~12K) = 19K 条
     * 换成 prefix 分桶 + 二分 → 最坏 33×log(N) ≈ 495 次比较，快 800×
     * 构建时机：reload_json / geoip_load_file 持 wrlock 时立即重建，
     * 热路径安全无锁读（构建期间 wrlock 阻塞热路径 rdlock）。 */
    if (ctx->src && ctx->src->sa_family != AF_UNSPEC && g_deny_cidr_n > 0) {
        char ip_s[INET6_ADDRSTRLEN] = {0};
        const struct sockaddr *s = ctx->src;
        if (s->sa_family == AF_INET)
            inet_ntop(AF_INET, &((const struct sockaddr_in *)s)->sin_addr, ip_s, sizeof(ip_s));
        if (!ban_is_private_ip(ip_s)) {
            int denied = 0;
            if (s->sa_family == AF_INET) {
                uint32_t h; memcpy(&h, &((const struct sockaddr_in *)s)->sin_addr, 4);
                uint32_t ip_host = ntohl(h);
                denied = bl_index_find_v4(&g_deny_index, ip_host);
            } else if (s->sa_family == AF_INET6) {
                const unsigned char *b = ((const struct sockaddr_in6 *)s)->sin6_addr.s6_addr;
                uint32_t ip_host[4];
                static const unsigned char zero10[10] = {0};
                if (memcmp(b, zero10, 10) == 0 && b[10] == 0xff && b[11] == 0xff) {
                    /* IPv4-mapped → 还原 IPv4 host-order */
                    ip_host[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16)
                               | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
                    denied = bl_index_find_v4(&g_deny_index, ip_host[0]);
                } else {
                    for (int i = 0; i < 4; ++i)
                        ip_host[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                                   | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
                    denied = bl_index_find_v6(&g_deny_index, ip_host);
                }
            }
            if (denied) { ctx->hit = BLACKLIST_IP; return; }
        }
    }

    /* === 读锁：UA + 号码前缀（条目极少 O(128)，rwlock 不是瓶颈） */
    pthread_rwlock_rdlock(&g_bl_rwlock);

    /* deny: UA */
    if (ctx->ua && ctx->ua[0] && g_deny_ua_n > 0) {
        for (int i = 0; i < g_deny_ua_n; ++i) {
            if (bl_ua_match(ctx->ua, &g_deny_ua[i])) {
                pthread_rwlock_unlock(&g_bl_rwlock);
                ctx->hit = BLACKLIST_UA;
                return;
            }
        }
    }
    /* deny: 被叫前缀 */
    if (ctx->callee && ctx->callee[0] && g_deny_called_n > 0) {
        for (int i = 0; i < g_deny_called_n; ++i) {
            if (bl_prefix_match(ctx->callee, &g_deny_called[i])) {
                pthread_rwlock_unlock(&g_bl_rwlock);
                ctx->hit = BLACKLIST_CALLED;
                return;
            }
        }
    }
    /* deny: 主叫前缀 */
    if (ctx->caller && ctx->caller[0] && g_deny_caller_n > 0) {
        for (int i = 0; i < g_deny_caller_n; ++i) {
            if (bl_prefix_match(ctx->caller, &g_deny_caller[i])) {
                pthread_rwlock_unlock(&g_bl_rwlock);
                ctx->hit = BLACKLIST_CALLER;
                return;
            }
        }
    }

    /* allowlist：配了但 value 空 or 无匹配 → DENIED_ALLOW
     * 语义等价 NIP "允许设备：FreeSWITCH*" —— 配了 allowlist 后白名单模式。
     * 任一维度配了 allow 才算进入白名单模式；没配的维度默认放行。 */
    int allow_hit = 0, allow_miss = 0;

    /* ★ REQ-PERF-CIDR-001：allow CIDR 也用快索引（无锁！）
     * 拆到 rwlock 外面，UA/号码前缀的 allow 留在 rwlock 内继续用线性遍历 */
    int allow_ip_hit = 0;
    if (g_allow_cidr_n > 0) {
        if (ctx->src && ctx->src->sa_family != AF_UNSPEC) {
            if (ctx->src->sa_family == AF_INET) {
                uint32_t h; memcpy(&h, &((const struct sockaddr_in *)ctx->src)->sin_addr, 4);
                uint32_t ip_host = ntohl(h);
                allow_ip_hit = bl_index_find_v4(&g_allow_index, ip_host);
            } else if (ctx->src->sa_family == AF_INET6) {
                const unsigned char *b = ((const struct sockaddr_in6 *)ctx->src)->sin6_addr.s6_addr;
                uint32_t ip_host[4];
                static const unsigned char zero10[10] = {0};
                if (memcmp(b, zero10, 10) == 0 && b[10] == 0xff && b[11] == 0xff) {
                    ip_host[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16)
                               | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
                    allow_ip_hit = bl_index_find_v4(&g_allow_index, ip_host[0]);
                } else {
                    for (int i = 0; i < 4; ++i)
                        ip_host[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                                   | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
                    allow_ip_hit = bl_index_find_v6(&g_allow_index, ip_host);
                }
            }
            if (allow_ip_hit) allow_hit++; else allow_miss++;
        } else {
            allow_miss++;
        }
    }

    /* allow: UA */
    if (g_allow_ua_n > 0) {
        if (ctx->ua && ctx->ua[0]) {
            int hit = 0;
            for (int i = 0; i < g_allow_ua_n; ++i)
                if (bl_ua_match(ctx->ua, &g_allow_ua[i])) { hit = 1; break; }
            if (hit) allow_hit++; else allow_miss++;
        } else {
            allow_miss++;  /* UA allow 配了但请求无 UA → 拒绝 */
        }
    }
    /* allow: 被叫前缀 */
    if (g_allow_called_n > 0) {
        if (ctx->callee && ctx->callee[0]) {
            int hit = 0;
            for (int i = 0; i < g_allow_called_n; ++i)
                if (bl_prefix_match(ctx->callee, &g_allow_called[i])) { hit = 1; break; }
            if (hit) allow_hit++; else allow_miss++;
        } else {
            allow_miss++;  /* called allow 配了但被叫不可查 → 拒绝 */
        }
    }
    /* allow: 主叫前缀 */
    if (g_allow_caller_n > 0) {
        if (ctx->caller && ctx->caller[0]) {
            int hit = 0;
            for (int i = 0; i < g_allow_caller_n; ++i)
                if (bl_prefix_match(ctx->caller, &g_allow_caller[i])) { hit = 1; break; }
            if (hit) allow_hit++; else allow_miss++;
        } else {
            allow_miss++;
        }
    }

    pthread_rwlock_unlock(&g_bl_rwlock);

    if (allow_miss > 0) {
        ctx->hit = BLACKLIST_DENIED_ALLOW;
    } else {
        ctx->hit = BLACKLIST_OK;
    }
}

/* Phase 4 兼容入口 —— 只查 deny IP/UA + fence_mode + method 禁用，
 * 不涉及 allowlist / 号码前缀（这些需要完整 ctx）。
 * b2bua.c Phase 4 调用点仍可直接用此函数；未来建议全量改 fence。 */
blacklist_result_t security_blacklist_check(const struct sockaddr *src,
                                            const char *ua)
{
    security_fence_ctx_t ctx = {0};
    ctx.src = src;
    ctx.ua = ua;
    ctx.method = SIP_M_UNKNOWN;  /* 无 method 信息 → 不查 method 禁用 */
    security_check_fence(&ctx);
    return ctx.hit;
}

/* fence_mode 快照（atomic 读取 —— b2bua.c 热路径可能直接查，
 * 避免每条包都进 fence_check 的第一行判断）。 */
int security_fence_mode_get(void)
{
    return __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED);
}

/* 命中日志：512:1 采样（与封禁命中同限流惯例，防扫描流量刷屏） */
void security_fence_log_drop(blacklist_result_t hit, const char *ip,
                             const char *ua, const char *method,
                             const char *caller, const char *callee)
{
    static unsigned n = 0;
    if (hit == BLACKLIST_OK) return;
    if (n++ % 512 == 0) {
        const char *why = "unknown";
        switch (hit) {
        case BLACKLIST_IP:    why = "ip_cidr"; break;
        case BLACKLIST_UA:    why = "ua"; break;
        case BLACKLIST_CALLED: why = "called_prefix"; break;
        case BLACKLIST_CALLER: why = "caller_prefix"; break;
        case BLACKLIST_METHOD: why = "method"; break;
        case BLACKLIST_DENIED_ALLOW: why = "allowlist-miss"; break;
        default: break;
        }
        log_notice("security",
                   "fence-drop: %s ip=%s ua=\"%s\" method=%s caller=%s callee=%s (dropped=%u)",
                   why,
                   (ip && ip[0]) ? ip : "-",
                   (ua && ua[0]) ? ua : "-",
                   method ? method : "-",
                   caller && caller[0] ? caller : "-",
                   callee && callee[0] ? callee : "-",
                   n);
    }
}

/* 兼容旧签名 —— 内部调 security_fence_log_drop */
void security_blacklist_log_drop(blacklist_result_t r, const char *ip,
                                 const char *ua, const char *method)
{
    security_fence_log_drop(r, ip, ua, method, NULL, NULL);
}

/* ==================================================================
 * REQ-EXT-API-005: Web → C YAML 持久化闭环
 *
 *   Web UI 改 Auto-Ban / fence / ratelimit → DB security_config 表
 *   → spawn_push(Kind::SecurityBlacklist) → JSON 带顶级字段
 *   → security.blacklist.reload <json> → C 内存 g_cfg.* 立即生效 ✅
 *   → security_cfg_save_yaml() → 原子写回 conf/nsbc.yaml ✅
 *                                  重启 nsbcd 也不丢 ✅
 *
 * save_yaml 策略（纯 C，零新依赖）：
 *   1) 读整个 yaml 到堆 buffer
 *   2) 找到 `security:` 顶层段落（以"security:"开头的缩进=0 的行）
 *   3) 在段落内逐 key 更新；不存在的 key 在段落末尾追加（缩进 2 空格）
 *      负责的 key：auto_ban, authfail_threshold, authfail_window_s,
 *      ban_duration_s, ratelimit_regs, ratelimit_window_s,
 *      ratelimit_invites, ratelimit_invites_active,
 *      fence_mode (0/1), method_blocked (uint32 hex)
 *   4) 原文件里 security.* 其他 key（block_on_register 等）原样保留
 *   5) tmp 文件写 → chmod 同原文件 → rename 原子替换
 *
 * 幂等安全：多次 reload 只更新我们负责的 key，不碰其他段落。
 * 非致命：yaml 不可写 / 路径没注入 → 仅 WARN log，reload 仍然成功。
 * ==================================================================*/
void security_set_yaml_path(const char *path)
{
    if (!path || !path[0]) return;
    snprintf(g_yaml_path, sizeof(g_yaml_path), "%s", path);
    log_info("security", "yaml path set: %s", g_yaml_path);
}

/* 辅助：在 YAML security: 段内按 key 替换一行值。
 * - 仅处理顶级段 "security:" 下的 2 空格缩进子 key
 * - 遇到下一个顶级段时自动停止（不会跳到 server/media 等其他段）
 * - valfmt 必须自带 \n（调用点格式统一为 "  key: value\n"）
 * - 扩展分支用独立 realloc + 后搜索，完全切断 GCC 对 *buf 派生指针的 use-after-free 跟踪
 * 返回 1=替换成功 / 0=未找到 / -1=错误 */
static int yaml_replace_key(char **buf, size_t *bufsz,
                            const char *key, const char *valfmt, ...)
{
    va_list ap;
    va_start(ap, valfmt);
    char want_line[512];
    int vret = vsnprintf(want_line, sizeof(want_line), valfmt, ap);
    va_end(ap);
    if (vret < 0 || (size_t)vret >= sizeof(want_line)) {
        return -1;
    }

    size_t klen = strlen(key);
    /* 构造精确 key 前缀 "  key:" 用于搜索 */
    char kprefix[64];
    int kpret = snprintf(kprefix, sizeof(kprefix), "  %s:", key);
    if (kpret <= 0 || (size_t)kpret >= sizeof(kprefix)) return -1;

    char *line = *buf;
    int in_security = 0;

    while (line && *line) {
        /* 顶级段检测：行首非空白、非注释 */
        if (line[0] != ' ' && line[0] != '\t' && line[0] != '#') {
            if (strncmp(line, "security:", 9) == 0) {
                in_security = 1;
            } else if (in_security) {
                break;
            }
        }

        if (in_security
            && strncmp(line, "  ", 2) == 0
            && strncmp(line + 2, key, klen) == 0
            && line[2 + klen] == ':') {

            char *eol = strchr(line, '\n');
            size_t old_len = eol ? (size_t)(eol - line + 1) : strlen(line);
            size_t new_len = strlen(want_line);

            if (new_len <= old_len) {
                /* 收缩分支 —— 无 realloc，保持原样 */
                memmove(line, want_line, new_len);
                for (size_t i = new_len; i < old_len - 1; ++i) line[i] = ' ';
                line[old_len - 1] = '\n';
                if (!eol) line[old_len] = '\0';
            } else {
                /* ==== 扩展分支 ====
                 * 关键：realloc 路径上绝对不能出现任何从 *buf 派生的
                 * 指针表达式（包括 line、line - *buf 等）。
                 * 先存所有纯值，realloc 后用 memmem 重新搜索定位。
                 * 这样 GCC 的 -Wuse-after-free 就跟踪不到任何从 *buf
                 * 派生的指针身份变更链。 */
                size_t needed = *bufsz + new_len - old_len;
                char *newbuf = realloc(*buf, needed);
                if (!newbuf) return -1;
                *buf = newbuf;
                *bufsz = needed;

                /* realloc 后用 memmem 纯值搜索重新定位目标行 ——
                 * 完全不依赖 realloc 前的任何派生指针 */
                char *found = memmem(*buf, strlen(*buf),
                                     kprefix, (size_t)kpret);
                if (!found) return -1;  /* 理论上不会发生 */

                memmove(found + new_len, found + old_len,
                        strlen(found + old_len) + 1);
                memcpy(found, want_line, new_len);
            }
            return 1;
        }

        char *eol = strchr(line, '\n');
        if (!eol) break;
        line = eol + 1;
    }
    return 0;
}

/* REQ-EXT-API-005: 原子写回 YAML security.段落。
 * 返回 0=成功 / -1=非致命错误（调用方按 WARN 处理）。 */
static int security_cfg_save_yaml(void)
{
    if (!g_yaml_path[0]) {
        /* 路径未注入（比如 main 直接二进制没调 security_set_yaml_path） */
        return -1;
    }

    /* 1) 读原文件 */
    FILE *fp = fopen(g_yaml_path, "r");
    if (!fp) {
        log_warn("security", "yaml save: cannot open %s (%s)",
                 g_yaml_path, strerror(errno));
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsize = ftell(fp);
    if (fsize < 0) { fclose(fp); return -1; }
    rewind(fp);

    size_t bufsz = (size_t)fsize + 8192; /* 留追加空间 */
    char *buf = malloc(bufsz);
    if (!buf) { fclose(fp); return -1; }
    size_t got = fread(buf, 1, (size_t)fsize, fp);
    buf[got] = '\0';

    /* 存原文件权限（tmp 继承） */
    struct stat st = {0};
    int orig_mode = 0644;
    if (stat(g_yaml_path, &st) == 0) orig_mode = st.st_mode & 07777;
    fclose(fp);

    /* 2) 在 buf 末尾追加 \n（防末尾没换行） */
    if (got > 0 && buf[got - 1] != '\n') {
        if (got + 1 >= bufsz) {
            char *nb = realloc(buf, bufsz + 1024);
            if (!nb) { free(buf); return -1; }
            buf = nb; bufsz += 1024;
        }
        buf[got++] = '\n';
        buf[got] = '\0';
    }

    /* 3) 逐 key 更新 */
    #define REPLACE_OR_APPEND(key, ...) do { \
        int did = yaml_replace_key(&buf, &bufsz, key, __VA_ARGS__); \
        if (did < 0) { free(buf); return -1; } \
    } while (0)
    /* ==== 只持久化安全行为参数（fail2ban 五维），不回写 ratelimit ====
     *
     * ratelimit_* 是运行时调优旋钮（注册/INVITE 速率限制），属于压测/运维
     * 场景下动态调节的参数，由 DB security_config 表作为 authoritative
     * 源。每次 fence reload 调 security_cfg_save_yaml() 时**不应该**
     * 把 DB 默认值覆盖回用户手动 sed 改过的 yaml。
     *
     * 如果用户确实需要 yaml 方式持久化 ratelimit，直接写 security 段
     * 下的 ratelimit_* 键即可（YAML 解析器会加载），reload 不会覆盖。
     */
    REPLACE_OR_APPEND("auto_ban",                 "  auto_ban: %s\n",
                      g_cfg.auto_ban ? "true" : "false");
    REPLACE_OR_APPEND("authfail_threshold",      "  authfail_threshold: %d\n",
                      g_cfg.authfail_threshold);
    REPLACE_OR_APPEND("authfail_window_s",       "  authfail_window_s: %d\n",
                      g_cfg.authfail_window_s);
    REPLACE_OR_APPEND("ban_duration_s",           "  ban_duration_s: %d\n",
                      g_cfg.ban_duration_s);
    /* ratelimit_regs / ratelimit_window_s / ratelimit_invites /
     * ratelimit_invites_active —— 跳过，不写回 yaml，DB security_config 为准 */

    /* fence_mode / method_blocked —— 可能在 security 段也可能没有
     * （硬编码默认值没写进 yaml），用 atomic 当前值 */
    int fm = __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED);
    uint32_t mb = __atomic_load_n(&g_method_blocked, __ATOMIC_RELAXED);
    REPLACE_OR_APPEND("fence_mode",     "  fence_mode: %d\n", fm);
    REPLACE_OR_APPEND("method_blocked", "  method_blocked: 0x%x\n", mb);
    #undef REPLACE_OR_APPEND

    /* 4) 原子写 tmp → chmod → rename */
    char tmppath[PATH_MAX + 16];
    snprintf(tmppath, sizeof(tmppath), "%s.tmp.%u",
             g_yaml_path, (unsigned)getpid());
    fp = fopen(tmppath, "w");
    if (!fp) {
        log_warn("security", "yaml save: cannot create %s (%s)",
                 tmppath, strerror(errno));
        free(buf); return -1;
    }
    size_t out = fwrite(buf, 1, strlen(buf), fp);
    fclose(fp);
    free(buf);
    if (out == 0) { unlink(tmppath); return -1; }
    if (chmod(tmppath, orig_mode) != 0) { unlink(tmppath); return -1; }
    if (rename(tmppath, g_yaml_path) != 0) {
        log_warn("security", "yaml save: rename failed %s → %s (%s)",
                 tmppath, g_yaml_path, strerror(errno));
        unlink(tmppath);
        return -1;
    }
    log_info("security", "yaml saved: %s (auto_ban=%d thr=%d win=%ds ban=%ds rl_regs=%d rl_win=%ds)",
             g_yaml_path, g_cfg.auto_ban, g_cfg.authfail_threshold,
             g_cfg.authfail_window_s, g_cfg.ban_duration_s,
             g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s);
    return 0;
}

/* === Web 推送全量替换（文档 §1/§7 + NIP Phase 5） ===
 * JSON schema：
 *   数组模式（兼容）：[{"type","kind"(deny/allow,默认deny),"value","comment","enabled"}, ...]
 *   对象模式（扩展）：{"fence_mode":0|1,"method_blocked":位图数字,
 *                     "rules":[...上面数组...]}
 * 单条非法跳过（不阻断整体）；deny/allow 各表独立；fence_mode/method_blocked
 * 独立 atomic store（整次 reload 完成后再原子换，避免中间态）。 */
int security_blacklist_reload_json(const char *json, char *out_err,
                                   size_t err_sz)
{
    if (out_err && err_sz) out_err[0] = '\0';
    if (!json || !json[0]) {
        if (out_err) snprintf(out_err, err_sz, "empty json");
        return NSBC_ERR;
    }

    cJSON *root = cJSON_Parse(json);
    if (!root) {
        if (out_err) snprintf(out_err, err_sz, "invalid json");
        return NSBC_ERR;
    }

    /* ★ R1 P0: calloc 堆分配 — BL_CIDR_MAX=16384 时 2 × 16384 × 224B ≈ 7MB，
     * Linux 默认 8MB 线程栈会爆。改为堆上，用完即 free。
     * 单 reload 独占调用，堆上临时分配一次不影响热路径。 */
    bl_cidr_t  *n_dc  = calloc(BL_CIDR_MAX, sizeof(*n_dc));
    bl_ua_t    *n_du  = calloc(BL_UA_MAX,   sizeof(*n_du));
    bl_prefix_t *n_dc2 = calloc(BL_PREFIX_MAX, sizeof(*n_dc2));
    bl_prefix_t *n_dcr = calloc(BL_PREFIX_MAX, sizeof(*n_dcr));
    bl_cidr_t  *n_ac  = calloc(BL_CIDR_MAX, sizeof(*n_ac));
    bl_ua_t    *n_au  = calloc(BL_UA_MAX,   sizeof(*n_au));
    bl_prefix_t *n_ac2 = calloc(BL_PREFIX_MAX, sizeof(*n_ac2));
    bl_prefix_t *n_acr = calloc(BL_PREFIX_MAX, sizeof(*n_acr));
    if (!n_dc || !n_ac || !n_du || !n_au || !n_dc2 || !n_dcr || !n_ac2 || !n_acr) {
        free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
        free(n_ac); free(n_au); free(n_ac2); free(n_acr);
        cJSON_Delete(root);
        if (out_err) snprintf(out_err, err_sz, "oom");
        return NSBC_ERR;
    }
    int ndc = 0, ndu = 0, ndc2 = 0, ndcr = 0;
    int nac = 0, nau = 0, nac2 = 0, nacr = 0;
    int skipped = 0;

    /* 顶级 fence_mode / method_blocked —— 对象模式 */
    int new_fence_mode = -1;         /* -1=不更新 */
    uint32_t new_method_blocked = 0xffffffffu;  /* 哨兵=不更新 */
    int new_auto_ban = -1;
    int new_authfail_threshold = -1;
    int new_authfail_window_s = -1;
    int new_ban_duration_s = -1;
    int new_ratelimit_regs = -1;
    int new_ratelimit_window_s = -1;
    int new_ratelimit_invites = -1;
    int new_ratelimit_invites_active = -1;

    cJSON *arr = NULL;
    if (cJSON_IsArray(root)) {
        arr = root;
    } else if (cJSON_IsObject(root)) {
        cJSON *jm = cJSON_GetObjectItem(root, "rules");
        if (cJSON_IsArray(jm)) arr = jm;
        cJSON *jf = cJSON_GetObjectItem(root, "fence_mode");
        if (cJSON_IsNumber(jf)) new_fence_mode = jf->valueint ? 1 : 0;
        cJSON *jmb = cJSON_GetObjectItem(root, "method_blocked");
        if (cJSON_IsNumber(jmb)) new_method_blocked = (uint32_t)jmb->valueint;

        /* fail2ban 五维（顶级 JSON 可选字段，缺省不更新） */
        cJSON *jab = cJSON_GetObjectItem(root, "auto_ban");
        if (cJSON_IsBool(jab)) new_auto_ban = cJSON_IsTrue(jab) ? 1 : 0;
        cJSON *jat = cJSON_GetObjectItem(root, "authfail_threshold");
        if (cJSON_IsNumber(jat) && jat->valueint >= 1 && jat->valueint <= 1000)
            new_authfail_threshold = jat->valueint;
        cJSON *jaw = cJSON_GetObjectItem(root, "authfail_window_s");
        if (cJSON_IsNumber(jaw) && jaw->valueint >= 1 && jaw->valueint <= 86400)
            new_authfail_window_s = jaw->valueint;
        cJSON *jbd = cJSON_GetObjectItem(root, "ban_duration_s");
        if (cJSON_IsNumber(jbd) && jbd->valueint >= 1 && jbd->valueint <= 604800)
            new_ban_duration_s = jbd->valueint;
        cJSON *jrr = cJSON_GetObjectItem(root, "ratelimit_regs");
        /* 0 = 禁用 REGISTER 令牌桶; 1..100000 有效 CPS */
        if (cJSON_IsNumber(jrr) && jrr->valueint >= 0 && jrr->valueint <= 100000)
            new_ratelimit_regs = jrr->valueint;
        cJSON *jrw = cJSON_GetObjectItem(root, "ratelimit_window_s");
        if (cJSON_IsNumber(jrw) && jrw->valueint >= 1 && jrw->valueint <= 3600)
            new_ratelimit_window_s = jrw->valueint;
        cJSON *jri = cJSON_GetObjectItem(root, "ratelimit_invites");
        /* 0 = 禁用 INVITE 被动限频; 1..100000 有效阈值 */
        if (cJSON_IsNumber(jri) && jri->valueint >= 0 && jri->valueint <= 100000)
            new_ratelimit_invites = jri->valueint;
        cJSON *jria = cJSON_GetObjectItem(root, "ratelimit_invites_active");
        /* 0 = 禁用 INVITE 主动限频; 1..100000 有效 CPS */
        if (cJSON_IsNumber(jria) && jria->valueint >= 0 && jria->valueint <= 100000)
            new_ratelimit_invites_active = jria->valueint;
    }
    if (!arr) {
        cJSON_Delete(root);
        free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
        free(n_ac); free(n_au); free(n_ac2); free(n_acr);
        if (out_err) snprintf(out_err, err_sz, "json must be array or object with rules");
        return NSBC_ERR;
    }

    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        const char *type    = cJSON_GetStringValue(cJSON_GetObjectItem(it, "type"));
        const char *kind_s  = cJSON_GetStringValue(cJSON_GetObjectItem(it, "kind"));
        const char *value   = cJSON_GetStringValue(cJSON_GetObjectItem(it, "value"));
        const char *comment = cJSON_GetStringValue(cJSON_GetObjectItem(it, "comment"));
        cJSON *jen = cJSON_GetObjectItem(it, "enabled");
        int enabled = cJSON_IsBool(jen) ? (cJSON_IsTrue(jen) ? 1 : 0) : 1;

        int kind = BL_KIND_DENY;
        if (kind_s && strcmp(kind_s, "allow") == 0) kind = BL_KIND_ALLOW;

        if (!type || !value || !value[0]) { ++skipped; continue; }

        #define FILL_CIDR(arr, arr_n, CAP, type_str) do { \
            if ((arr_n) >= (CAP)) { ++skipped; break; } \
            bl_cidr_t *r = &(arr)[(arr_n)]; \
            if (bl_parse_cidr(value, &r->family, r->net, &r->prefix) != 0) { \
                log_warn("security", "fence reload: invalid %s '%s' skipped", type_str, value); \
                ++skipped; break; \
            } \
            r->enabled = (uint8_t)enabled; \
            snprintf(r->value, sizeof(r->value), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            ++(arr_n); \
        } while (0)

        #define FILL_UA(arr, arr_n, CAP, type_str) do { \
            size_t vl = strlen(value); \
            if (vl == 0 || vl > BL_VAL_MAX || (arr_n) >= (CAP)) { ++skipped; break; } \
            bl_ua_t *r = &(arr)[(arr_n)]; \
            snprintf(r->pattern, sizeof(r->pattern), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            r->enabled = (uint8_t)enabled; \
            ++(arr_n); \
        } while (0)

        #define FILL_PREFIX(arr, arr_n, CAP, type_str) do { \
            size_t vl = strlen(value); \
            if (vl == 0 || vl > BL_VAL_MAX || (arr_n) >= (CAP)) { ++skipped; break; } \
            bl_prefix_t *r = &(arr)[(arr_n)]; \
            snprintf(r->prefix, sizeof(r->prefix), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            r->enabled = (uint8_t)enabled; \
            ++(arr_n); \
        } while (0)

        if (strcmp(type, "ip_cidr") == 0) {
            if (kind == BL_KIND_DENY) FILL_CIDR(n_dc, ndc, BL_CIDR_MAX, "cidr");
            else FILL_CIDR(n_ac, nac, BL_CIDR_MAX, "cidr");
        } else if (strcmp(type, "ua") == 0) {
            if (kind == BL_KIND_DENY) FILL_UA(n_du, ndu, BL_UA_MAX, "ua");
            else FILL_UA(n_au, nau, BL_UA_MAX, "ua");
        } else if (strcmp(type, "called_prefix") == 0) {
            if (kind == BL_KIND_DENY) FILL_PREFIX(n_dc2, ndc2, BL_PREFIX_MAX, "called_prefix");
            else FILL_PREFIX(n_ac2, nac2, BL_PREFIX_MAX, "called_prefix");
        } else if (strcmp(type, "caller_prefix") == 0) {
            if (kind == BL_KIND_DENY) FILL_PREFIX(n_dcr, ndcr, BL_PREFIX_MAX, "caller_prefix");
            else FILL_PREFIX(n_acr, nacr, BL_PREFIX_MAX, "caller_prefix");
        } else {
            log_warn("security", "fence reload: unknown type '%s' skipped", type);
            ++skipped;
        }
    }
    cJSON_Delete(root);

    pthread_rwlock_wrlock(&g_bl_rwlock);
    memcpy(g_deny_cidr, n_dc, sizeof(g_deny_cidr));
    g_deny_cidr_n = ndc;
    memcpy(g_deny_ua, n_du, sizeof(g_deny_ua));
    g_deny_ua_n = ndu;
    memcpy(g_deny_called, n_dc2, sizeof(g_deny_called));
    g_deny_called_n = ndc2;
    memcpy(g_deny_caller, n_dcr, sizeof(g_deny_caller));
    g_deny_caller_n = ndcr;
    memcpy(g_allow_cidr, n_ac, sizeof(g_allow_cidr));
    g_allow_cidr_n = nac;
    memcpy(g_allow_ua, n_au, sizeof(g_allow_ua));
    g_allow_ua_n = nau;
    memcpy(g_allow_called, n_ac2, sizeof(g_allow_called));
    g_allow_called_n = nac2;
    memcpy(g_allow_caller, n_acr, sizeof(g_allow_caller));
    g_allow_caller_n = nacr;
    /* ★ REQ-PERF-CIDR-001：CIDR 快索引重建 — memcpy 完原数组立即构建，
     * 持 wrlock 期间热路径 rdlock 阻塞，构建完 unlock 后热路径直接读新索引 */
    bl_rebuild_indexes_locked();
    pthread_rwlock_unlock(&g_bl_rwlock);

    /* fence_mode / method_blocked 独立 atomic store（整次 reload 完成后） */
    if (new_fence_mode >= 0) __atomic_store_n(&g_fence_mode, new_fence_mode, __ATOMIC_RELAXED);
    if (new_method_blocked != 0xffffffffu) __atomic_store_n(&g_method_blocked, new_method_blocked, __ATOMIC_RELAXED);

    /* fail2ban 五维直接更新 g_cfg（热路径 ban_note_* 直接读，无锁） */
    if (new_auto_ban >= 0)               g_cfg.auto_ban = new_auto_ban;
    if (new_authfail_threshold >= 0)     g_cfg.authfail_threshold = new_authfail_threshold;
    if (new_authfail_window_s >= 0)      g_cfg.authfail_window_s = new_authfail_window_s;
    if (new_ban_duration_s >= 0)         g_cfg.ban_duration_s = new_ban_duration_s;
    if (new_ratelimit_regs >= 0)         g_cfg.ratelimit_regs = new_ratelimit_regs;
    if (new_ratelimit_window_s >= 0)     g_cfg.ratelimit_window_s = new_ratelimit_window_s;
    if (new_ratelimit_invites >= 0)     g_cfg.ratelimit_invites = new_ratelimit_invites;
    if (new_ratelimit_invites_active >= 0) g_cfg.ratelimit_invites_active = new_ratelimit_invites_active;

    log_notice("security",
               "fence reload: deny(cidr=%d ua=%d called=%d caller=%d) "
               "allow(cidr=%d ua=%d called=%d caller=%d) fence=%d mblk=0x%x "
               "auto_ban=%d thr=%d win=%ds ban=%ds rl_regs=%d rl_win=%ds "
               "skipped=%d (db authoritative)",
               ndc, ndu, ndc2, ndcr, nac, nau, nac2, nacr,
               __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED),
               __atomic_load_n(&g_method_blocked, __ATOMIC_RELAXED),
               g_cfg.auto_ban, g_cfg.authfail_threshold, g_cfg.authfail_window_s,
               g_cfg.ban_duration_s, g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s,
               skipped);

    /* REQ-EXT-API-005: 内存态已经生效 ✅；
     * 再原子写回 YAML —— 让 nsbcd 重启后仍然生效（持久化闭环）。
     * 非致命：yaml 不可写 → WARN 就行，reload 本身仍然成功。 */
    (void)security_cfg_save_yaml();

    free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
    free(n_ac); free(n_au); free(n_ac2); free(n_acr);
    return NSBC_OK;

    #undef FILL_CIDR
    #undef FILL_UA
    #undef FILL_PREFIX
}

/* NIP 默认 UA 黑名单种子（文档 ua_black.txt，60+ 条）。
 * YAML 未配置 ua_blacklist 时自动加载，零配置可用。
 * 命中这些 UA 的设备一律静默丢弃（deny）。 */
static const char *const g_nip_default_ua_deny[] = {
    /* === NIP 核心扫描器 === */
    "friendly-scanner",   /* SIPVicious friendly scanner */
    "sipvicious",         /* SIPVicious svmap/svwar/svcrack/svbrute */
    "sipsak",             /* SIP Swiss Army Knife */
    "sip-scan",           /* sip-scan SIP port scanner */
    "siparmyknife",       /* Metasploit siparmyknife */
    "sipcli",             /* ser sipcli testing tool */
    "sipv",               /* SIPVicious v4 scanning */
    "sip-user-agent",     /* generic scan signature */
    "simpleSIP",          /* SimpleSIP scanner variant */
    "CSipSimple",         /* CSipSimple brute-force tool */
    "SIPUserAgent",       /* generic SIP scan UA */

    /* === 恶意/伪造 PBX 设备 UA === */
    "Cisco-SIPGateway",   /* forged Cisco gateway scanning */
    "Cisco-CUCM",         /* forged CUCM */
    "fpbx",               /* FreePBX scanning */
    "PolycomSoundPointIP",/* forged Polycom */
    "PolycomVVX",         /* forged Polycom */
    "tandberg",           /* forged Tandberg */
    "mitel",              /* forged Mitel */
    "communitgatepro",    /* forged CommuniGate */
    "zxmvc8900",          /* forged ZTE video conf */
    "zte",                /* forged ZTE */
    "avaya",              /* forged Avaya */
    "agfeo",              /* forged AGFEO */
    "telovoxpbx",         /* forged Telovox */
    "abto",               /* forged ABTO */
    "linksys",            /* forged Linksys */
    "kamailio",           /* forged Kamailio scanning */
    "sippy",              /* forged Sippy scanning */
    "mera",               /* forged MERA */
    "webitel",            /* forged Webitel */
    "technicolor",        /* forged Technicolor */
    "sphairon",           /* forged Sphairon */
    "smartswitch",        /* forged Smartswitch */
    "astpp",              /* forged ASTPP */
    "devolo",             /* forged Devolo */

    /* === 注册/密码爆破工具 === */
    "voxalot",            /* Voxalot SIP registration brute */
    "pplsip",             /* pplsip brute force */
    "3cxphonesystem",     /* 3CX brute variant */
    "mizuphone",          /* MizuPhone brute tool */
    "ozeki",              /* Ozeki brute variant */
    "iwar",               /* iWar brute-force scanner */
    "sundayddr",          /* Sundayddos SIP DoS tool */
    "independant",        /* Independent SIP scanner */
    "skipper",            /* Skipper SIP probe */
    "rv",                 /* generic SIP scan signature */
    "hello",              /* generic SIP probe hello */
    "voip",               /* generic SIP scan */
    "test agent",         /* generic scan */
    "vaxsipuseragent",    /* VaxSIPUserAgent brute */
    "vaxisipuseragent",   /* VaxIPUserAgent brute */
    "tramb2017",          /* Tramb2017 SIP flood */

    /* === 已知恶意伪装 === */
    "&",                  /* corrupted UA = SIP DRDoS */
    "zxcvfdf11",          /* known scanner signature */
    "fgfd",               /* known scanner signature */
    "97",                 /* known minimal UA scan */
    "ipbx-2.11.0",        /* forged IPBX flood */
    "VOS2009 V2.1.1.5",   /* forged VOS2009 */
    "NWS_SIP_v1.00",      /* NWS SIP scanner */
    "cisco",              /* catch-all: any forged Cisco */
    "pjsip",              /* catch-all: any pjsip-based scanner */
    "gulp",               /* Gulp SIP DoS */
    "sivus",              /* SIVuS scanner */
    "nxnxbxa",            /* known scanner */
    /* ★ REG-FIX: 删除 "mic"（原注释 generic scan）。
     * bl_ua_match 是 strcasestr 裸子串匹配，"mic" 会命中所有 MicroSIP 客户端
     * （UA="MicroSIP/3.23.6" → 含 "Mic"），把合法软电话整类拦死。
     * 实测日志：fence-drop: ua ip=... ua="MicroSIP/3.23.6" method=REGISTER。
     * 泛化短串的误杀面远大于其拦截收益，移除。 */
    "tmd",                /* generic scan */
    "badua",              /* generic bad UA */

    NULL  /* sentinel */
};

/* YAML 种子加载（init 一次）：security.blacklist_cidrs /
 * security.ua_blacklist 逗号列表 → deny 表。YAML ua_blacklist 为空时
 * 自动追加 NIP 默认 60+ 条 UA 黑名单，零配置可用。
 * Web 推送到达后被 DB 全量替换（数据库为准，YAML/NIP 仅 fallback）。 */
static void bl_seed_from_cfg(void)
{
    pthread_rwlock_wrlock(&g_bl_rwlock);
    g_deny_cidr_n = 0;  g_deny_ua_n = 0;
    g_deny_called_n = 0; g_deny_caller_n = 0;
    g_allow_cidr_n = 0; g_allow_ua_n = 0;
    g_allow_called_n = 0; g_allow_caller_n = 0;

    /* 1. YAML blacklist_cidrs → deny cidr */
    if (g_cfg.blacklist_cidrs[0]) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", g_cfg.blacklist_cidrs);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            if (g_deny_cidr_n >= BL_CIDR_MAX) break;
            bl_cidr_t *r = &g_deny_cidr[g_deny_cidr_n];
            if (bl_parse_cidr(tok, &r->family, r->net, &r->prefix) != 0) {
                log_warn("security",
                         "fence seed: invalid cidr '%s' skipped", tok);
                memset(r, 0, sizeof(*r));
                continue;
            }
            r->enabled = 1;
            snprintf(r->value, sizeof(r->value), "%s", tok);
            snprintf(r->comment, sizeof(r->comment), "yaml");
            ++g_deny_cidr_n;
        }
    }
    /* 2. YAML ua_blacklist → deny ua */
    int yaml_ua_n = 0;
    if (g_cfg.ua_blacklist[0]) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", g_cfg.ua_blacklist);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            if (g_deny_ua_n >= BL_UA_MAX) break;
            size_t tl = strlen(tok);
            if (tl == 0 || tl > BL_VAL_MAX) continue;
            bl_ua_t *r = &g_deny_ua[g_deny_ua_n];
            snprintf(r->pattern, sizeof(r->pattern), "%s", tok);
            snprintf(r->comment, sizeof(r->comment), "yaml");
            r->enabled = 1;
            ++g_deny_ua_n; ++yaml_ua_n;
        }
    }
    /* 3. YAML ua_blacklist 为空 → 追加 NIP 默认 UA 黑名单 */
    if (yaml_ua_n == 0) {
        for (const char *const *pp = g_nip_default_ua_deny; *pp; ++pp) {
            if (g_deny_ua_n >= BL_UA_MAX) break;
            if (!*pp || !**pp) continue;
            size_t tl = strlen(*pp);
            if (tl >= BL_VAL_MAX) continue;
            bl_ua_t *r = &g_deny_ua[g_deny_ua_n];
            snprintf(r->pattern, sizeof(r->pattern), "%s", *pp);
            snprintf(r->comment, sizeof(r->comment), "nip-default");
            r->enabled = 1;
            ++g_deny_ua_n;
        }
    }
    int nc = g_deny_cidr_n, nu = g_deny_ua_n;
    /* ★ REQ-PERF-CIDR-001：seed 完整体替换 deny/allow 表后立即重建索引 */
    bl_rebuild_indexes_locked();
    pthread_rwlock_unlock(&g_bl_rwlock);

    if (yaml_ua_n == 0)
        log_info("security",
                 "fence seed: deny(cidr=%d ua=%d) [nip-default ua loaded]",
                 nc, nu);
    else
        log_info("security",
                 "fence seed: deny(cidr=%d ua=%d) [yaml]", nc, nu);
}

/* === b2b_register_hook 回调 ===
 * security 在 REGISTER 链最前置位置：
 *   1. 统一静态黑名单（IP CIDR + UA，Web 安全中心管理）→ PERM_DENIED
 *      （文档 §4：置于 auto-ban 之前；命中不进 401/403、不计入 auto-ban）
 *   2. 动态封禁表命中（auto_ban）→ PERM_DENIED（silent drop）
 *   3. 静态 CIDR 黑名单命中（block_on_register，YAML 旧路径）→ PERM_DENIED
 * 未命中 → NSBC_OK（让链继续走 registrar / 其他模块）。 */
static int sec_reg_cb(sip_tr_proto_t proto, const nsbc_sa_t *src,
                      sip_msg_t *m, const char *raw, size_t rawlen,
                      sip_txn_t *txn, void *ud)
{
    (void)proto; (void)raw; (void)rawlen; (void)txn;
    security_cfg_t *cfg = (security_cfg_t *)ud;
    if (!cfg) return NSBC_OK;

    char ip[INET6_ADDRSTRLEN] = {0};
    /* ★ WS/WSS 入向的 src 是 AF_UNSPEC + hidden ws_conn* —— 还原真实客户端 IP，
     * 否则 allow CIDR 维度恒 miss，配了白名单的部署会把 WebRTC 注册全部静默丢弃。 */
    nsbc_sa_t real_src;
    const nsbc_sa_t *fsrc = src;
    if (sig_ws_src_real_sa(src, &real_src))
        fsrc = &real_src;
    sa_to_ip_str(fsrc, ip, sizeof(ip));

    /* ★ 私网 IP 快速放行 —— RFC 1918 / loopback / link-local / IPv6 内网
     * 都是内部设备（分机/网关/自连通/WebRTC 桥），不可能是外部扫描者。
     * 完全跳过 fence + auto-ban（零锁、零遍历、零计数、最安全）。
     *
     * 之前的做法是"进 fence 内部跳过 deny CIDR"，但还是要拿 rwlock
     * + 遍历 deny UA 表 60+ 条 + 可能的 allowlist。对每包都是浪费。 */
    if (ip[0] && ban_is_private_ip(ip)) {
        return NSBC_OK;
    }

    /* 1. NIP 完整围栏：method + IP + UA（REGISTER 无主叫/被叫）
     *    命中 → 静默丢弃 NSBC_PERM_DENIED（不进 401/403、不计入 auto-ban）。
     *    优先级：method 禁用 → deny 全表 → allowlist 未命中。 */
    {
        char ua[256] = {0};
        if (m) {
            sip_hdr_t *uh = sip_hdr_get(m, SIP_H_USER_AGENT);
            if (uh && uh->value.p && uh->value.len > 0) {
                size_t un = uh->value.len;
                if (un > sizeof(ua) - 1) un = sizeof(ua) - 1;
                memcpy(ua, uh->value.p, un);
                ua[un] = '\0';
            }
        }
        security_fence_ctx_t fctx = {0};
        fctx.src = (const struct sockaddr *)fsrc;
        fctx.method = SIP_M_REGISTER;
        fctx.ua = ua;
        security_check_fence(&fctx);
        if (fctx.hit != BLACKLIST_OK) {
            security_fence_log_drop(fctx.hit, ip, ua, "REGISTER", NULL, NULL);
            return NSBC_PERM_DENIED;
        }
    }

    if (!ip[0]) return NSBC_OK;  /* AF_UNSPEC 空地址 → 放行（WS 桥等） */

    /* Ratelimit：纯频率，覆盖 MicroSIP 扫用户表场景。
     * 阈值/窗口从 g_cfg 读（init / Web reload 均可调整）。 */
    if (cfg->auto_ban && ban_note_reg_req(ip)) {
        log_warn("security",
                 "ratelimit auto-ban ip=%s: %d REGISTERs in %ds window, banning %ds",
                 ip, cfg->ratelimit_regs, cfg->ratelimit_window_s,
                 ban_duration_for_strikes(cfg->ban_duration_s, 1, (uint32_t)cfg->ban_duration_max_s));
        return NSBC_PERM_DENIED;
    }

    /* 动态封禁：命中即静默丢（限频采样日志，防攻击流量刷屏）
     * CGNAT 修复：排除 BAN_REASON_INV_FLOOD（inv flood ban 不应 block REGISTER） */
    if (cfg->auto_ban && ban_is_banned(ip, BAN_REASON_AUTH_FAIL | BAN_REASON_REG_REQ | BAN_REASON_INV_REQ)) {
        /* P2-3：多个 reactor 线程并发调用，采样计数改线程局部 */
        static _Thread_local unsigned ban_drop_n = 0;
        if (ban_drop_n++ % 512 == 0)
            log_notice("security",
                       "REGISTER silent-drop: banned ip=%s (dropped=%u)",
                       ip, ban_drop_n);
        return NSBC_PERM_DENIED;
    }

    /* L1276 security_check_ip 旧路径 —— 私网 IP 跳过（和 ban_is_banned 一致）。
     * 管理员不太可能把整个 10.0.0.0/8 配成 CIDR 黑名单；
     * 如果真配了，大概率是 Web 安全中心误操作。 */
    if (!cfg->block_on_register) return NSBC_OK;  /* 静态黑名单未启用 → 放行 */
    if (ban_is_private_ip(ip)) return NSBC_OK;   /* ★ 私网跳过 —— 和 auto-ban 一致 */
    if (security_check_ip(ip, cfg)) {
        log_notice("security", "REGISTER PERM_DENIED ip=%s (blacklist)", ip);
        return NSBC_PERM_DENIED;   /* ★ silent drop：黑产连 401 都收不到 */
    }
    return NSBC_OK;
}

/* ==================================================================
 * 内置动态封禁（in-process fail2ban）
 *
 * 公网暴露后恶意 REGISTER 暴力破解：认证失败在窗口内累计超阈值
 * → 自动封禁源 IP。封禁期间 REGISTER（sec_reg_cb）与 INVITE
 * （guard 链）均静默丢弃。表为内存态，重启进程即清零（解封途径）。
 *
 * 实现：FNV-1a 哈希 + 桶链表 + 全局 mutex（攻击流量为每秒百级，
 * 单锁足够；正常呼叫路径不受影响——只在 REGISTER 403 后计数）。
 * ==================================================================*/
typedef struct ban_ent {
    char ip[INET6_ADDRSTRLEN];
    int  fails;              /* 窗口内累计 authfail 次数 */
    int  reqs;               /* 窗口内累计 REGISTER 请求次数（ratelimit） */
    int  inv_req;            /* 被动：窗口内累计 INVITE/REGISTER 事务层分配失败次数
                             * （txn slab NOMEM/NOSPC 时 b2bua 上报的 flood 指标） */
    int  inv_count;          /* 主动：窗口内累计新 INVITE 到达次数（per-IP 频率）
                             * b2bua 在 txn_server_input 之前上报；
                             * 阈值 ratelimit_invites_active，共用 ratelimit_window_s。 */
    uint64_t win_start;      /* 计数窗口起点（mono ms） */
    uint64_t ban_until;      /* 封禁到期时刻（mono ms） */
    uint64_t last_act;       /* 最近活动（满表驱逐用） */
    uint64_t last_ok;        /* 最近一次成功注册/成功通话（信任窗口起点） */
    int  strikes;            /* 累计封禁次数（递进封禁） */
    int  ban_reason;         /* 当前 ban_until 触发原因（位掩码） */
    struct ban_ent *next;
} ban_ent_t;

#define BAN_HASH_BUCKETS 256   /* 2 的幂（与 hash 掩码对齐） */
#define BAN_MAX_ENTRIES  4096
/* 成功活动（REGISTER 认证通过 / 通话接通）后的信任窗口：窗口内该 IP 的
 * auto-ban 计数只清零、不封禁 —— 办公 NAT 高话务、大量合法注册不会被
 * 频率阈值误杀；真正的攻击者不会有成功注册/接通。手动封禁不受影响。 */
#define BAN_TRUST_AFTER_OK_MS 300000u   /* 300s */

static pthread_mutex_t g_ban_lock = PTHREAD_MUTEX_INITIALIZER;
static ban_ent_t *g_ban_tab[BAN_HASH_BUCKETS];
static int g_ban_count;

/* FNV-1a 32 位（项目惯例，与 cachedb 同款） */
static unsigned ban_hash(const char *s)
{
    unsigned h = 2166136261u;
    while (*s) {
        h ^= (unsigned char)*s++;
        h *= 16777619u;
    }
    return h & (BAN_HASH_BUCKETS - 1);
}

static ban_ent_t *ban_find_locked(const char *ip)
{
    for (ban_ent_t *e = g_ban_tab[ban_hash(ip)]; e; e = e->next)
        if (strcmp(e->ip, ip) == 0)
            return e;
    return NULL;
}

/* 满表驱逐（锁内）：先清「封禁与窗口均已过期」的死项；
 * 仍满则驱逐 last_act 最旧的（正常客户 IP 很少触达 4096 上限）。
 * 返回驱逐后是否腾出空间。 */
static int ban_evict_locked(uint64_t now)
{
    int freed = 0;
    for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
        ban_ent_t **pp = &g_ban_tab[b];
        while (*pp) {
            ban_ent_t *e = *pp;
            uint64_t win_end = e->win_start +
                (uint64_t)g_cfg.authfail_window_s * 1000;
            if (e->ban_until <= now && win_end <= now) {
                *pp = e->next;
                free(e);
                --g_ban_count;
                ++freed;
            } else {
                pp = &e->next;
            }
        }
    }
    if (freed > 0)
        return 1;
    /* 全是活跃项：驱逐最旧 */
    ban_ent_t *oldest = NULL;
    for (int b = 0; b < BAN_HASH_BUCKETS; ++b)
        for (ban_ent_t *e = g_ban_tab[b]; e; e = e->next)
            if (!oldest || e->last_act < oldest->last_act)
                oldest = e;
    if (!oldest)
        return g_ban_count < BAN_MAX_ENTRIES;
    log_warn("security", "ban table full, evict oldest ip=%s", oldest->ip);
    ban_ent_t **pp = &g_ban_tab[ban_hash(oldest->ip)];
    while (*pp && *pp != oldest)
        pp = &(*pp)->next;
    if (*pp) {
        *pp = oldest->next;
        free(oldest);
        --g_ban_count;
    }
    return 1;
}

/* 递进封禁时长：第 n 次封禁 = base * 2^(n-1)，上限 max_s（0=不限；默认 7 天） */
static uint32_t ban_duration_for_strikes(uint32_t base_s, int strikes, uint32_t max_s)
{
    if (strikes <= 1) return base_s;
    /* P2-2：移位前钳制，strikes 过大时 (strikes-1)>=32 属于移位 UB */
    int shift = strikes - 1;
    if (shift > 31) shift = 31;
    uint64_t d = (uint64_t)base_s << shift;
    if (max_s > 0 && d > max_s) d = max_s;
    if (d > 0xFFFFFFFFu) d = 0xFFFFFFFFu;
    return (uint32_t)d;
}

/* 认证失败上报：窗口内计数，超阈值递进封禁。
 * 返回 1=本次上报触发了封禁。 */
static int ban_note_fail(const char *ip)
{
    if (ban_is_private_ip(ip)) return 0;
    if (ip_in_allowlist(ip)) return 0;  /* GeoIP 白名单 → 可信来源不计数不封禁 */
    uint64_t now = nsbc_now_ms();
    int banned_now = 0;
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (!e) {
        if (g_ban_count >= BAN_MAX_ENTRIES && !ban_evict_locked(now)) {
            pthread_mutex_unlock(&g_ban_lock);
            return 0;
        }
        e = calloc(1, sizeof(*e));
        if (!e) { pthread_mutex_unlock(&g_ban_lock); return 0; }
        snprintf(e->ip, sizeof(e->ip), "%s", ip);
        e->win_start = now;
        unsigned b = ban_hash(ip);
        e->next = g_ban_tab[b];
        g_ban_tab[b] = e;
        ++g_ban_count;
    }
    e->last_act = now;
    if (e->ban_until > now) { pthread_mutex_unlock(&g_ban_lock); return 0; }
    if (now - e->win_start > (uint64_t)g_cfg.authfail_window_s * 1000) {
        e->win_start = now; e->fails = 0;
    }
    /* 信任窗口：近期成功注册/通话过 → 视为正常客户，不封禁（见
     * BAN_TRUST_AFTER_OK_MS 注释；攻击者不会有成功活动） */
    if (now - e->last_ok < BAN_TRUST_AFTER_OK_MS) {
        e->fails = 0;
        e->win_start = now;
        pthread_mutex_unlock(&g_ban_lock);
        return 0;
    }
    if (++e->fails >= g_cfg.authfail_threshold) {
        e->strikes++;
        e->ban_until = now + (uint64_t)ban_duration_for_strikes(g_cfg.ban_duration_s, e->strikes, (uint32_t)g_cfg.ban_duration_max_s) * 1000;
        e->ban_reason |= BAN_REASON_AUTH_FAIL;
        banned_now = 1;
    }
    pthread_mutex_unlock(&g_ban_lock);
    return banned_now;
}

/* REGISTER ratelimit：纯频率，窗口内超阈值直接封（不管认证成败）。
 * 覆盖 MicroSIP 扫用户表场景——不停 REGISTER 触发 404/403 但没 authfail。
 * 阈值/窗口从 g_cfg 读（init / Web reload 均可调整）。 */
static int ban_note_reg_req(const char *ip)
{
    if (ban_is_private_ip(ip)) return 0;
    if (ip_in_allowlist(ip)) return 0;  /* GeoIP 白名单 → 可信来源不计数不封禁 */
    uint64_t now = nsbc_now_ms();
    int banned_now = 0;
    int window_s = g_cfg.ratelimit_window_s > 0 ? g_cfg.ratelimit_window_s : 60;
    int regs_thr = g_cfg.ratelimit_regs > 0 ? g_cfg.ratelimit_regs : 20;
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (!e) {
        if (g_ban_count >= BAN_MAX_ENTRIES && !ban_evict_locked(now)) {
            pthread_mutex_unlock(&g_ban_lock);
            return 0;
        }
        e = calloc(1, sizeof(*e));
        if (!e) { pthread_mutex_unlock(&g_ban_lock); return 0; }
        snprintf(e->ip, sizeof(e->ip), "%s", ip);
        e->win_start = now;
        unsigned b = ban_hash(ip);
        e->next = g_ban_tab[b];
        g_ban_tab[b] = e;
        ++g_ban_count;
    }
    e->last_act = now;
    if (e->ban_until > now) { pthread_mutex_unlock(&g_ban_lock); return 0; }
    if (now - e->win_start > (uint64_t)window_s * 1000) {
        e->win_start = now; e->reqs = 0;
    }
    if (now - e->last_ok < BAN_TRUST_AFTER_OK_MS) {
        e->reqs = 0;
        e->win_start = now;
        pthread_mutex_unlock(&g_ban_lock);
        return 0;
    }
    if (++e->reqs >= regs_thr) {
        e->strikes++;
        e->ban_until = now + (uint64_t)ban_duration_for_strikes(g_cfg.ban_duration_s, e->strikes, (uint32_t)g_cfg.ban_duration_max_s) * 1000;
        e->ban_reason |= BAN_REASON_REG_REQ;
        banned_now = 1;
    }
    pthread_mutex_unlock(&g_ban_lock);
    return banned_now;
}

/* 检测 IPv4 私网段 / loopback —— 这些 IP 属于内部分机/网关/自连通，
 * auto-ban 不应该对内网 IP 生效（用户误触发 flood 直接封 3600s）。
 *
 * 覆盖：
 *   10.0.0.0/8       — Class A 私网
 *   172.16.0.0/12    — Class B 私网
 *   192.168.0.0/16   — Class C 私网
 *   127.0.0.0/8      — loopback
 *   169.254.0.0/16   — link-local（ZTA / 云实例常见）
 *
 * IPv6 auto-ban 暂未实现，所以只做 v4。返回 1=私网, 0=公网。 */
static int ban_is_private_ip(const char *ip_str)
{
    if (!ip_str || !ip_str[0]) return 0;

    /* === 先试 IPv6 纯地址 ===
     * ::ffff:a.b.c.d 这种 v4-mapped 会先被 strncmp 吃掉走 v4 路径。
     * 纯 IPv6 地址在这里 inet_pton(AF_INET6) 成功，做私网判断。 */
    struct in6_addr a6;
    if (inet_pton(AF_INET6, ip_str, &a6) == 1) {
        /* ::1 loopback */
        static const unsigned char v6_loop[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
        if (memcmp(a6.s6_addr, v6_loop, 16) == 0) return 1;
        /* :: unspecified */
        static const unsigned char v6_zero[16] = {0};
        if (memcmp(a6.s6_addr, v6_zero, 16) == 0) return 1;
        /* fc00::/7 unique local（RFC 4193：fc00::/8 未分配 + fd00::/8 站点本地） */
        if ((a6.s6_addr[0] & 0xfe) == 0xfc) return 1;
        /* fe80::/10 link-local */
        if (a6.s6_addr[0] == 0xfe && (a6.s6_addr[1] & 0xc0) == 0x80) return 1;
        return 0;  /* 其他 v6 视为公网 */
    }

    /* === IPv4 路径 ===
     * IPv4-mapped IPv6 兼容：Linux dual-stack socket 上 IPv4 包可能被表示为
     * ::ffff:a.b.c.d —— 截取末尾 IPv4 部分再判断私网。 */
    const char *ipv4_part = ip_str;
    if (strncmp(ip_str, "::ffff:", 7) == 0 && ip_str[7])
        ipv4_part = ip_str + 7;

    uint32_t ip;
    int rc = ipv4_to_uint32(ipv4_part, &ip);
    if (rc != 0) {
        static unsigned dbg_bad = 0;
        if (dbg_bad++ % 256 == 0)
            log_warn("security",
                     "ban_is_private_ip: ipv4_to_uint32 FAIL ip_str='%s' ipv4_part='%s' rc=%d",
                     ip_str, ipv4_part, rc);
        return 0;
    }

    /* ip 是 ntohl 后的**主机序 big-endian 值**（最高位 = 第 1 个 octet）。
     * 例："10.0.0.25" → inet_pton s_addr=0x1900000a(主机序原始值) → ntohl → 0x0a000019
     * 高位在前：o1=10(最高), o2=0, o3=0, o4=25(最低) */
    uint8_t o1 = (uint8_t)(ip >> 24);           /* 第 1 个 octet (最高位) */
    uint8_t o2 = (uint8_t)((ip >> 16) & 0xff);  /* 第 2 个 octet */

    /* 127.0.0.0/8      — loopback */
    if (o1 == 127) return 1;
    /* 10.0.0.0/8       — Class A private */
    if (o1 == 10) return 1;
    /* 172.16.0.0/12    — Class B private (172.16.0.0 ~ 172.31.255.255) */
    if (o1 == 172 && (o2 & 0xf0) == 0x10) return 1;
    /* 192.168.0.0/16   — Class C private */
    if (o1 == 192 && o2 == 168) return 1;
    /* 169.254.0.0/16   — link-local */
    if (o1 == 169 && o2 == 254) return 1;
    /* 100.64.0.0/10    — CGNAT (RFC 6598，云运营商内部网) */
    if (o1 == 100 && (o2 & 0xc0) == 0x40) return 1;
    /* 0.0.0.0/8        — "this network" (本机/未指定源) */
    if (o1 == 0) return 1;
    return 0;
}

/* === GeoIP CIDR allowlist/deny 快速查询 ===
 * 从 g_allow_cidr[] / g_deny_cidr[] 表里查，加读锁。
 * 表为空 → 返回 0（不命中）。
 * allowlist 命中 → 整个 auto-ban 路径跳过（reactor 收包放行 + fail2ban 不计数）。
 * deny CIDR 命中 → security_is_blocked 里直接 silent drop。
 *
 * ★ 关键：sockaddr 必须带正确的 sa_family，否则 bl_ip_match 按 AF_INET6
 * 解析 IPv4 地址会匹配失败。先试 AF_INET，不行再 AF_INET6。 */
static int ip_in_allowlist(const char *ip_str)
{
    if (!ip_str || !ip_str[0] || g_allow_cidr_n == 0) return 0;
    /* ★ REQ-PERF-CIDR-001：快索引查找，彻底去 rwlock！ */
    uint32_t ip_host[4]; int is_v4 = 0;
    struct sockaddr_in6 sa6 = {0};
    sa6.sin6_family = AF_INET6;
    if (inet_pton(AF_INET, ip_str, &sa6.sin6_addr.s6_addr[12]) == 1) {
        is_v4 = 1;
        ip_host[0] = ((uint32_t)sa6.sin6_addr.s6_addr[12] << 24)
                   | ((uint32_t)sa6.sin6_addr.s6_addr[13] << 16)
                   | ((uint32_t)sa6.sin6_addr.s6_addr[14] << 8)
                   | (uint32_t)sa6.sin6_addr.s6_addr[15];
    } else if (inet_pton(AF_INET6, ip_str, &sa6.sin6_addr) == 1) {
        const unsigned char *b = sa6.sin6_addr.s6_addr;
        if (memcmp(b, "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff", 12) == 0) {
            is_v4 = 1;
            ip_host[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16)
                       | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
        } else {
            for (int i = 0; i < 4; ++i)
                ip_host[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                           | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
        }
    } else {
        return 0;
    }
    return is_v4
        ? bl_index_find_v4(&g_allow_index, ip_host[0])
        : bl_index_find_v6(&g_allow_index, ip_host);
}

static int ip_in_deny_cidr(const char *ip_str)
{
    if (!ip_str || !ip_str[0] || g_deny_cidr_n == 0) return 0;
    /* ★ REQ-PERF-CIDR-001：快索引查找，彻底去 rwlock！ */
    uint32_t ip_host[4]; int is_v4 = 0;
    struct sockaddr_in6 sa6 = {0};
    sa6.sin6_family = AF_INET6;
    if (inet_pton(AF_INET, ip_str, &sa6.sin6_addr.s6_addr[12]) == 1) {
        is_v4 = 1;
        ip_host[0] = ((uint32_t)sa6.sin6_addr.s6_addr[12] << 24)
                   | ((uint32_t)sa6.sin6_addr.s6_addr[13] << 16)
                   | ((uint32_t)sa6.sin6_addr.s6_addr[14] << 8)
                   | (uint32_t)sa6.sin6_addr.s6_addr[15];
    } else if (inet_pton(AF_INET6, ip_str, &sa6.sin6_addr) == 1) {
        const unsigned char *b = sa6.sin6_addr.s6_addr;
        if (memcmp(b, "\x00\x00\x00\x00\x00\x00\x00\x00\x00\x00\xff\xff", 12) == 0) {
            is_v4 = 1;
            ip_host[0] = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16)
                       | ((uint32_t)b[14] << 8) | (uint32_t)b[15];
        } else {
            for (int i = 0; i < 4; ++i)
                ip_host[i] = ((uint32_t)b[i * 4] << 24) | ((uint32_t)b[i * 4 + 1] << 16)
                           | ((uint32_t)b[i * 4 + 2] << 8) | (uint32_t)b[i * 4 + 3];
        }
    } else {
        return 0;
    }
    return is_v4
        ? bl_index_find_v4(&g_deny_index, ip_host[0])
        : bl_index_find_v6(&g_deny_index, ip_host);
}

/* 主动 INVITE flood 检测：per-IP 窗口内新 INVITE 到达次数。
 * 阈值 ratelimit_invites_active（默认 20），共用 ratelimit_window_s（默认 60s）。
 * （被动 alloc-fail 计数 ban_note_inv_fail 已删除：alloc-fail 是全局容量信号，
 *  会连坐恰好经过的合法用户——2026-11-15 生产事故。）
 * 正常合法呼叫不会触发（坐席并发远低于 20 INVITE/s per IP）。
 * b2bua 在 txn_server_input 之前调本函数（纯 notify，返回值忽略）。 */
static int ban_note_inv_count(const char *ip)
{
    if (!g_cfg.auto_ban) return 0;
    if (ban_is_private_ip(ip)) return 0;
    if (ip_in_allowlist(ip)) return 0;  /* GeoIP 白名单 → 可信来源不计数不封禁 */
    int window_s = g_cfg.ratelimit_window_s > 0 ? g_cfg.ratelimit_window_s : 60;
    int thr = g_cfg.ratelimit_invites_active > 0 ? g_cfg.ratelimit_invites_active : 20;
    if (thr <= 0) return 0;
    uint64_t now = nsbc_now_ms();
    int banned_now = 0;
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (!e) {
        if (g_ban_count >= BAN_MAX_ENTRIES && !ban_evict_locked(now)) {
            pthread_mutex_unlock(&g_ban_lock);
            return 0;
        }
        e = calloc(1, sizeof(*e));
        if (!e) { pthread_mutex_unlock(&g_ban_lock); return 0; }
        snprintf(e->ip, sizeof(e->ip), "%s", ip);
        e->win_start = now;
        unsigned b = ban_hash(ip);
        e->next = g_ban_tab[b];
        g_ban_tab[b] = e;
        ++g_ban_count;
    }
    e->last_act = now;
    if (e->ban_until > now) { pthread_mutex_unlock(&g_ban_lock); return 0; }
    if (now - e->win_start > (uint64_t)window_s * 1000) {
        e->win_start = now; e->inv_count = 0;
    }
    if (now - e->last_ok < BAN_TRUST_AFTER_OK_MS) {
        e->inv_count = 0;
        e->win_start = now;
        pthread_mutex_unlock(&g_ban_lock);
        return 0;
    }
    if (++e->inv_count >= thr) {
        e->strikes++;
        e->ban_until = now + (uint64_t)ban_duration_for_strikes(g_cfg.ban_duration_s, e->strikes, (uint32_t)g_cfg.ban_duration_max_s) * 1000;
        e->ban_reason |= BAN_REASON_INV_FLOOD;
        banned_now = 1;
    }
    pthread_mutex_unlock(&g_ban_lock);
    return banned_now;
}

/* 成功清零：auth OK 后清除该 IP 的 fails/reqs/inv_req/inv_count 计数，
 * 并记录 last_ok —— 进入信任窗口，后续频率/失败计数不再触发封禁。
 * 正常用户偶尔输错密码不会被封死。 */
static void ban_clear_counts(const char *ip)
{
    uint64_t now = nsbc_now_ms();
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (e && e->ban_until <= now) {
        e->fails = 0;
        e->reqs = 0;
        e->inv_req = 0;
        e->inv_count = 0;
        e->win_start = now;
        e->last_act = now;
        e->last_ok = now;
    }
    pthread_mutex_unlock(&g_ban_lock);
}

/* 成功通话上报（CALL_OK）：记录 last_ok。若该 IP 尚无计数条目则无需建项——
 * 没有条目就不可能有计数、更不会被频控阈值封禁。 */
static void ban_note_success(const char *ip)
{
    uint64_t now = nsbc_now_ms();
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (e && e->ban_until <= now) {
        e->fails = 0;
        e->reqs = 0;
        e->inv_count = 0;
        e->win_start = now;
        e->last_act = now;
        e->last_ok = now;
    }
    pthread_mutex_unlock(&g_ban_lock);
}

/* 封禁查询：1=封禁中（顺手刷新 last_act 供驱逐参考）
 * 私网 IP 跳过 —— auto-ban 不应封内网（用户误触发 flood 直接封 3600s 很坑）。
 * 管理员手动配 blacklist 里的内网 IP 仍能通过 bl_ip_match 生效。
 *
 * @param allow_reasons  允许匹配的 ban_reason 位掩码：
 *   传 BAN_REASON_AUTH_FAIL|BAN_REASON_REG_REQ → reactor 层前置检查（REGISTER 也 block）
 *   传 BAN_REASON_ALL（= 0x0F 所有位）→ INVITE 入口检查（全 block）
 *   传 0 → 兼容旧语义（所有 ban 原因都 block）
 *
 * 设计意图（CGNAT 关键修复）：
 *   运营商级 NAT 把多个用户汇聚到同一出口 IP，其中一人发 INVITE flood →
 *   不能把同 IP 的正常 REGISTER 也封死。所以 INVITE flood 的 ban 只在
 *   b2bua INVITE 入口生效；reactor 层前置检查只 block REGISTER auth fail /
 *   REGISTER ratelimit 这类真正针对注册的威胁。 */
/* 内部版本：调用方已完成私网判定，跳过重复的 inet_pton（P1-1 热路径优化）。
 * ban_is_banned 仅在此之上加私网前置检查，语义完全一致。 */
static int ban_is_banned_nopriv(const char *ip, int allow_reasons)
{
    /* 表空时零成本返回：不取 clock、不碰全局锁。仅作提示，竞争下漏判一包可接受。 */
    if (__atomic_load_n(&g_ban_count, __ATOMIC_RELAXED) == 0)
        return 0;
    uint64_t now = nsbc_now_ms();
    int hit = 0;
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *e = ban_find_locked(ip);
    if (e) {
        e->last_act = now;
        if (e->ban_until > now) {
            if (allow_reasons == 0) {
                /* 兼容旧语义：任何 ban_reason 都 block */
                hit = 1;
            } else if (e->ban_reason == 0) {
                /* 旧 ban 条目（ban_reason 未设置）→ 假设是 INVITE flood 触发的
                 * 新逻辑下 inv flood ban 不应该 block REGISTER，所以 reactor 层放行。
                 * INVITE 入口传 BAN_REASON_ALL（0x0F）+ ban_reason==0 时也放行 INVITE
                 * 太激进，这里对旧条目一律放行（让它们等自然过期）。 */
                hit = 0;
            } else if (e->ban_reason & allow_reasons) {
                /* ban_reason 与 allow_reasons 有交集 → block */
                hit = 1;
            }
            /* ban_reason 有值但与 allow_reasons 无交集 → 放行（CGNAT 核心逻辑） */
        }
    }
    pthread_mutex_unlock(&g_ban_lock);
    return hit;
}

/* 对外版本：保留私网跳过（ban producer / guard / INVITE 入口共用）。 */
static int ban_is_banned(const char *ip, int allow_reasons)
{
    if (ban_is_private_ip(ip)) return 0;
    return ban_is_banned_nopriv(ip, allow_reasons);
}

/* reactor 层前置封禁/黑名单查询（recvfrom 后 parse 前调用）。
 * 只查 IP：ban_is_banned（动态 auto-ban 表）+ security_check_ip（静态 CIDR 黑名单）。
 * 不查 UA/号码前缀——它们需要 parse 后的 SIP 头，放在 b2bua 层更合适。
 * 返回 1=静默丢弃，0=放行。 */
int security_is_blocked(const nsbc_sa_t *src)
{
    if (!src) return 0;
    /* P1-1 快速路径：deny/allow CIDR 与封禁表全空、且静态黑名单未启用时，
     * 直接放行，不做 inet_ntop/inet_pton、不取任何全局锁。
     * g_ban_count 用原子读作提示——即便与并发插入存在极窄竞争而漏判一包，
     * 下一包即恢复，符合“尽力而为”的封禁语义，但不影响已存在的封禁条目
     * （因为一旦非 0，就会走完整路径）。 */
    if (g_allow_cidr_n == 0 && g_deny_cidr_n == 0 &&
        !g_cfg.block_on_register && !g_cfg.block_on_invite &&
        __atomic_load_n(&g_ban_count, __ATOMIC_RELAXED) == 0)
        return 0;
    /* Key must be the PURE IP (no port): nsbc_sa_fmt() appends ":port",
     * which never matches the ban table (keyed by pure IP from
     * registrar/guard paths) nor parses as an address for CIDR matching.
     * sa_to_ip_str() is the same formatter the ban producers use. */
    char ip[INET6_ADDRSTRLEN] = {0};
    sa_to_ip_str(src, ip, sizeof(ip));
    if (!ip[0]) return 0;

    /* === Layer 0: GeoIP deny CIDR（最高优先级，先于一切）===
     * 命中 → 直接 silent drop，不进入后续任何逻辑 */
    if (ip_in_deny_cidr(ip)) {
        static unsigned dcnt = 0;
        if (dcnt++ % 1024 == 0)
            log_notice("security",
                       "security_is_blocked ip=%s via deny CIDR (GeoIP)", ip);
        return 1;
    }

    /* === Layer 0: GeoIP allowlist（可信来源跳过整个 auto-ban 路径）===
     * 命中 → 放行 + 跳过 ban_is_banned（allowlist 里的 IP 不应该被动态封禁）
     * 这是用户诉求的核心修复：GeoIP allowlist 在 auto-ban 之前检查 */
    if (ip_in_allowlist(ip)) return 0;

    /* 0. 私网跳过 —— auto-ban producer 端已经 skip，这里再加一层入口 skip
     *    双保险：动态 ban 表 + 静态 CIDR 黑名单都不应该封私网段
     *    （管理员不太可能把整个 10.0.0.0/8 配成黑名单，那会封掉内网所有设备）。 */
    if (ban_is_private_ip(ip)) return 0;
    /* 1. 动态封禁表（auto-ban）—— CGNAT 关键修复：
     *    只 block BAN_REASON_AUTH_FAIL / BAN_REASON_REG_REQ / BAN_REASON_INV_REQ
     *    排除 BAN_REASON_INV_FLOOD（INVITE 主动频率）—— 运营商 NAT 把多个用户汇
     *    聚到同一出口 IP，其中一人发 INVITE flood 不能把同 IP 的正常 REGISTER
     *    也封死。INVITE flood ban 延后到 b2bua INVITE 入口再 block。 */
    if (ban_is_banned_nopriv(ip, BAN_REASON_AUTH_FAIL | BAN_REASON_REG_REQ | BAN_REASON_INV_REQ)) {
        static unsigned dbg = 0;
        if (dbg++ % 1024 == 0)
            log_notice("security",
                       "security_is_blocked ip=%s via ban_is_banned (auth_fail|reg_req|inv_req)",
                       ip);
        return 1;
    }
    /* 2. 静态 CIDR 黑名单（仅 block_on_register/invite 启用时） */
    if ((g_cfg.block_on_register || g_cfg.block_on_invite) &&
        security_check_ip(ip, &g_cfg)) {
        static unsigned dbg2 = 0;
        if (dbg2++ % 1024 == 0)
            log_notice("security",
                       "security_is_blocked ip=%s via security_check_ip CIDR (block_on_reg=%d block_on_inv=%d)",
                       ip, g_cfg.block_on_register, g_cfg.block_on_invite);
        return 1;
    }
    return 0;
}

/* INVITE 入口专用 ban 检查（b2bua.c txn_server_input 之前调用）。
 * 与 security_is_blocked 的区别：
 *   security_is_blocked → reactor 层前置，排除 INVITE flood ban（CGNAT 放行 REGISTER）
 *   security_check_inv_ban → INVITE 入口，所有 ban 原因都生效（inv flood 就是用来 block INVITE 的）
 * 静态 CIDR 黑名单在 INVITE 路径继续生效（deny CIDR 里的 INVITE 应该被封）。 */
int security_check_inv_ban(const nsbc_sa_t *src)
{
    if (!src) return 0;
    char ip[INET6_ADDRSTRLEN] = {0};
    sa_to_ip_str(src, ip, sizeof(ip));
    if (!ip[0]) return 0;

    /* GeoIP deny CIDR（最高优先级） */
    if (ip_in_deny_cidr(ip)) return 1;

    /* 动态封禁表 — 所有 ban_reason 都 block INVITE */
    if (ban_is_banned(ip, BAN_REASON_ALL))
        return 1;

    return 0;
}

/* CDR END emit 时查 threat — 只读、无副作用、线程安全。
 * 顺序：ban（已封禁）→ blacklist（静态 deny）→ return 1。
 * 两个查询都加各自的锁，都是 hash 桶链表遍历（O(1)~O(k)）。 */
int security_get_threat(const char *ip, char *reason_out, size_t reason_sz)
{
    if (!reason_out || reason_sz == 0) return 0;
    reason_out[0] = '\0';
    if (!ip || !ip[0]) return 0;

    /* 1. 动态封禁表（优先级最高 — 已被 auto_ban 判定为恶意） */
    uint64_t ban_until = 0;   /* ★ P0 fix: lock 内拷贝值，lock 外只读栈变量 */
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t *be = ban_find_locked(ip);
    if (be) ban_until = be->ban_until;
    pthread_mutex_unlock(&g_ban_lock);
    if (ban_until > 0 && ban_until > nsbc_now_ms()) {
        snprintf(reason_out, reason_sz, "ban");
        return 1;
    }

    /* 2. 静态黑名单（CIDR / UA deny 表） */
    if (g_cfg.block_on_register || g_cfg.block_on_invite) {
        if (security_check_ip(ip, &g_cfg)) {
            snprintf(reason_out, reason_sz, "blacklist");
            return 1;
        }
    }

    return 0;
}

/* ==== GeoIP 批量 CIDR 文件加载 ====
 * 每行一个 CIDR，支持 # 注释和空行。追加到现有 deny/allow 表（JSON 交互式规则在前）。
 * 注意：必须在 security_blacklist_reload_json 之后调用（后者整体替换 deny/allow 表）。 */
int security_geoip_load_file(const char *path, int kind, char *out_err, size_t err_sz)
{
    if (out_err && err_sz) out_err[0] = '\0';
    if (!path || !path[0]) {
        if (out_err) snprintf(out_err, err_sz, "path empty");
        return -1;
    }
    if (kind != BL_KIND_DENY && kind != BL_KIND_ALLOW) {
        if (out_err) snprintf(out_err, err_sz, "invalid kind %d", kind);
        return -1;
    }

    FILE *f = fopen(path, "r");
    if (!f) {
        if (out_err) snprintf(out_err, err_sz, "fopen(%s): %s", path, strerror(errno));
        return -1;
    }

    /* ---- 1. 先全部读到堆上临时数组（避免 wrlock 内 IO；BL_CIDR_MAX=16384 栈上 3.6MB 会爆）---- */
    bl_cidr_t *tmp = calloc(BL_CIDR_MAX, sizeof(*tmp));
    if (!tmp) {
        if (out_err) snprintf(out_err, err_sz, "oom for tmp[%d]", BL_CIDR_MAX);
        fclose(f);
        return -1;
    }
    int count = 0, skipped = 0;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        /* strip leading/trailing whitespace */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        size_t plen = strlen(p);
        while (plen > 0 && (p[plen-1] == '\n' || p[plen-1] == '\r' ||
                            p[plen-1] == ' ' || p[plen-1] == '\t')) p[--plen] = '\0';
        if (plen == 0 || p[0] == '#') continue;

        if (count >= BL_CIDR_MAX) {
            skipped++;
            continue;
        }
        int fam; uint32_t net[4]; int prefix;
        if (bl_parse_cidr(p, &fam, net, &prefix) != 0) {
            skipped++;
            continue;
        }
        bl_cidr_t *r = &tmp[count];
        r->family = fam;
        memcpy(r->net, net, sizeof(net));
        r->prefix = prefix;
        r->enabled = 1;
        snprintf(r->value, sizeof(r->value), "%s", p);
        snprintf(r->comment, sizeof(r->comment), "geoip");
        count++;
    }
    fclose(f);

    if (count == 0) {
        free(tmp);
        if (out_err) snprintf(out_err, err_sz, "no valid CIDRs in %s (%d skipped)", path, skipped);
        return -2;
    }

    /* ---- 2. wrlock 下追加到正式表 ---- */
    pthread_rwlock_wrlock(&g_bl_rwlock);
    if (kind == BL_KIND_DENY) {
        int base = g_deny_cidr_n;
        int cap  = BL_CIDR_MAX - base;
        int to_add = count < cap ? count : cap;
        for (int i = 0; i < to_add; ++i) {
            g_deny_cidr[base + i] = tmp[i];
        }
        g_deny_cidr_n = base + to_add;
        /* ★ REQ-PERF-CIDR-001：增量追加 deny 表后立即重建索引 */
        bl_rebuild_indexes_locked();
        pthread_rwlock_unlock(&g_bl_rwlock);
        free(tmp);
        log_notice("security",
                   "geoip: loaded %d deny CIDRs from %s (skipped=%d, cap_used=%d/%d)",
                   to_add, path, skipped + (count - to_add), g_deny_cidr_n, BL_CIDR_MAX);
        return to_add;
    } else {
        int base = g_allow_cidr_n;
        int cap  = BL_CIDR_MAX - base;
        int to_add = count < cap ? count : cap;
        for (int i = 0; i < to_add; ++i) {
            g_allow_cidr[base + i] = tmp[i];
        }
        g_allow_cidr_n = base + to_add;
        /* ★ REQ-PERF-CIDR-001：增量追加 allow 表后立即重建索引 */
        bl_rebuild_indexes_locked();
        pthread_rwlock_unlock(&g_bl_rwlock);
        free(tmp);
        log_notice("security",
                   "geoip: loaded %d allow CIDRs from %s (skipped=%d, cap_used=%d/%d)",
                   to_add, path, skipped + (count - to_add), g_allow_cidr_n, BL_CIDR_MAX);
        return to_add;
    }
}

static void ban_clear_all(void)
{
    pthread_mutex_lock(&g_ban_lock);
    for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
        ban_ent_t *e = g_ban_tab[b];
        while (e) {
            ban_ent_t *n = e->next;
            free(e);
            e = n;
        }
        g_ban_tab[b] = NULL;
    }
    g_ban_count = 0;
    pthread_mutex_unlock(&g_ban_lock);
}

/* === b2b_guard_hook 回调（INVITE 入口检查 + 认证失败上报） === */
static int sec_guard_cb(const char *src_ip, b2b_guard_evt_t evt, void *ud)
{
    (void)ud;
    if (!src_ip || !src_ip[0]) return NSBC_OK;

    /* ★ 私网 IP 快速放行 —— 和 sec_reg_cb 一致。
     * 完全跳过 ban mutex + hash 查找 + 计数更新。
     * ban_note_* / ban_is_banned 内部虽然也有 private IP 跳过，
     * 但还是要拿锁 + 哈希 + 链表遍历 —— 全是浪费。 */
    int priv = ban_is_private_ip(src_ip);
    if (priv) return NSBC_OK;
    {
        static unsigned dbg_guard_priv = 0;
        if (dbg_guard_priv++ % 256 == 0)
            log_notice("security",
                       "sec_guard_cb src_ip='%s' ban_is_private_ip=%d (should be 1 for 10.x!)",
                       src_ip, priv);
    }

    if (evt == B2B_GUARD_AUTH_FAIL) {
        if (!g_cfg.auto_ban) return NSBC_OK;
        if (ban_note_fail(src_ip)) {
            log_warn("security",
                     "auto-ban ip=%s: %d auth failures in %ds window, "
                     "banning for %ds (silent-drop REGISTER/INVITE)",
                     src_ip, g_cfg.authfail_threshold,
                     g_cfg.authfail_window_s, g_cfg.ban_duration_s);
        }
        return NSBC_OK;
    }

    if (evt == B2B_GUARD_AUTH_OK) {
        if (g_cfg.auto_ban) ban_clear_counts(src_ip);
        return NSBC_OK;
    }

    if (evt == B2B_GUARD_CALL_OK) {
        /* 通话接通：进入信任窗口，之后的高话务/偶发失败不再 auto-ban */
        if (g_cfg.auto_ban) ban_note_success(src_ip);
        return NSBC_OK;
    }

    if (evt == B2B_GUARD_INVITE_FAIL) {
        /* b2bua 在 txn_server_input 返回负码时上报（slab 满/NOMEM/NOSPC）。
         * ★ 2026-11-15 修复：alloc-fail 是**全局容量**信号，不是该 IP 的攻击
         * 证据 —— slab 被其他 IP 的 flood 占满时，恰好经过的合法用户
         * （REGISTER/INVITE）会连续失败并被计入本 IP 的 fail 计数 → 误 ban
         * 3600s（生产事故：注册 IP 被扫描 flood 连坐封禁，注册不上）。
         * per-IP 攻击检测由 B2B_GUARD_INVITE_COUNT（主动速率限制）承担；
         * alloc-fail 只记日志做容量告警，不再计入 auto-ban。 */
        static unsigned fail_dbg = 0;
        if (fail_dbg++ % 30 == 0)
            log_warn("security",
                     "txn slab alloc-fail ip=%s (global capacity exhausted, NOT "
                     "banning — check core.max_calls / attacker flood)",
                     src_ip);
        return NSBC_OK;  /* 纯观测，不计入 auto-ban */
    }

    if (evt == B2B_GUARD_INVITE_COUNT) {
        /* b2bua 在 txn_server_input 之前上报每个新 INVITE（主动防护）。
         * 累计 inv_count 超 ratelimit_invites_active 阈值 → auto-ban。
         * 攻击者还没造成 slab 压力就被封，正常合法呼叫不会触发。 */
        if (ban_note_inv_count(src_ip)) {
            log_warn("security",
                     "auto-ban ip=%s: %d new INVITEs in %ds window, "
                     "banning for %ds (INVITE flood detected, active ratelimit)",
                     src_ip, g_cfg.ratelimit_invites_active > 0 ? g_cfg.ratelimit_invites_active : 20,
                     g_cfg.ratelimit_window_s > 0 ? g_cfg.ratelimit_window_s : 60,
                     ban_duration_for_strikes(g_cfg.ban_duration_s, 1, (uint32_t)g_cfg.ban_duration_max_s));
        }
        return NSBC_OK;  /* 纯上报，拦截在 ban_is_banned 处生效 */
    }

    /* B2B_GUARD_INVITE：动态封禁 + 静态 CIDR 黑名单
     * 所有 ban_reason 都 block INVITE（inv flood ban 本来就是用来封 INVITE 的） */
    if (g_cfg.auto_ban && ban_is_banned(src_ip, BAN_REASON_ALL)) {
        /* P2-3：多个 reactor 线程并发调用，采样计数改线程局部 */
        static _Thread_local unsigned ban_drop_n = 0;
        if (ban_drop_n++ % 512 == 0)
            log_notice("security",
                       "INVITE silent-drop: banned ip=%s (dropped=%u)",
                       src_ip, ban_drop_n);
        return NSBC_PERM_DENIED;
    }
    if (g_cfg.block_on_invite && security_check_ip(src_ip, &g_cfg)) {
        log_notice("security", "INVITE PERM_DENIED ip=%s (blacklist)", src_ip);
        return NSBC_PERM_DENIED;
    }
    return NSBC_OK;
}

/* ==================================================================
 * OAM 命令（CCMD 注册表）：Web 封禁管理（查看/搜索/解禁）
 *   security.ban.list [filter]   列出封禁+观察条目（filter=IP 子串）
 *   security.ban.unban <ip>      解禁（清除该 IP 全部状态）
 *   security.ban.clear           清空整表（应急）
 * ==================================================================*/
static int cmd_ban_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    const char *filter = NULL;
    if (argc >= 1 && argv[0][0]) {
        char *s = argv[0];
        /* OAM 框架 nc 管道调用 argv[0] 会把命令名也塞进来：
         *  "security.ban.list"       → 无 filter
         *  "security.ban.list 192"  → filter = "192"
         *  "192"                    → 直接就是 filter（绕过命令名）
         *  先剥命令名前缀再 trim 才是真正的 filter */
        const char *cmd = "security.ban.list";
        size_t cmdlen = strlen(cmd);
        if (strncmp(s, cmd, cmdlen) == 0) {
            s += cmdlen;  /* 跳过命令名 */
        }
        /* trim 前后空白 + \r\n */
        while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
        size_t len = strlen(s);
        while (len > 0 && (s[len-1] == ' ' || s[len-1] == '\t' ||
                           s[len-1] == '\r' || s[len-1] == '\n'))
            s[--len] = '\0';
        if (s[0]) filter = s;
    }
    uint64_t now = nsbc_now_ms();

    /* 锁内快照到堆数组，锁外输出——io_printf 走网络 send，禁止持
     * g_ban_lock 阻塞（REGISTER 热路径的 ban_is_banned 在等这把锁）。 */
    typedef struct {
        char ip[INET6_ADDRSTRLEN];
        int banned, fails;
        uint64_t remain, ago;
    } ban_snap_t;
    ban_snap_t *snaps = NULL;
    int n_out = 0, n_banned = 0, total = 0;

    pthread_mutex_lock(&g_ban_lock);
    if (g_ban_count > 0)
        snaps = calloc((size_t)g_ban_count, sizeof(*snaps));
    if (snaps) {
        for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
            for (ban_ent_t *e = g_ban_tab[b]; e; e = e->next) {
                if (filter && !strstr(e->ip, filter))
                    continue;
                ban_snap_t *s = &snaps[n_out++];
                snprintf(s->ip, sizeof(s->ip), "%s", e->ip);
                s->banned = e->ban_until > now;
                s->fails = e->fails;
                s->remain = s->banned ? (e->ban_until - now) / 1000 + 1 : 0;
                s->ago = now > e->last_act ? (now - e->last_act) / 1000 : 0;
                if (s->banned) ++n_banned;
            }
        }
    }
    total = g_ban_count;
    pthread_mutex_unlock(&g_ban_lock);

    for (int i = 0; i < n_out; ++i)
        c->io_printf(c->io_ud,
                     "ent ip=%s state=%s fails=%d remaining_s=%llu "
                     "act_ago_s=%llu\n",
                     snaps[i].ip, snaps[i].banned ? "ban" : "watch",
                     snaps[i].fails, (unsigned long long)snaps[i].remain,
                     (unsigned long long)snaps[i].ago);
    free(snaps);

    /* 汇总行在尾（Web 解析只认 ent 行，CLI 用户看统计） */
    c->io_printf(c->io_ud, "bans=%d shown=%d total=%d\n",
                 n_banned, n_out, total);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* security.ban.add <ip> [duration_s] — 运维手动封 IP（跳过 fail2ban 阈值）。
 * 用途：ops 在面板上看到某个 IP 明显是扫描器/攻击源但还没到 auto-ban 阈值时，
 * 一键封死。duration 默认取 security.ban_duration_s（schema 默认 3600）。
 * 若该 IP 已被 auto-ban，会延长剩余时间到 max(auto-ban_until, now+duration)。 */
static int cmd_ban_add(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (argc < 1 || !argv[0][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.ban.add <ip> [duration_s]\n");
        return NSBC_ERR;
    }
    /* ip parse：复用 cmd_ban_unban 的粘合格式/分参数 + trim 模式 */
    char ip[INET6_ADDRSTRLEN * 2];
    const char *cmd = "security.ban.add";
    size_t cmdlen = strlen(cmd);
    if (strncmp(argv[0], cmd, cmdlen) == 0) {
        snprintf(ip, sizeof(ip), "%s", argv[0] + cmdlen);
    } else {
        snprintf(ip, sizeof(ip), "%s", argv[0]);
    }
    char *p = ip;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t ilen = strlen(p);
    while (ilen > 0 && (p[ilen-1] == ' ' || p[ilen-1] == '\t' ||
                        p[ilen-1] == '\r' || p[ilen-1] == '\n'))
        p[--ilen] = '\0';
    if (!p[0] && argc >= 2 && argv[1] && argv[1][0]) {
        p = argv[1];
        ilen = strlen(p);
        while (ilen > 0 && (p[ilen-1] == ' ' || p[ilen-1] == '\t' ||
                            p[ilen-1] == '\r' || p[ilen-1] == '\n'))
            p[--ilen] = '\0';
    }
    if (!p[0]) {
        c->io_printf(c->io_ud, "ERR ip empty after trim\n");
        return NSBC_ERR;
    }

    /* duration_s：可选，从第二个参数取；否则 g_cfg.ban_duration_s；max_security 封顶 */
    long duration_s = g_cfg.ban_duration_s;
    if (argc >= 3 && argv[2] && argv[2][0]) {
        const char *dp = argv[2];
        while (*dp == ' ' || *dp == '\t') dp++;
        duration_s = strtol(dp, NULL, 10);
        if (duration_s <= 0)
            duration_s = g_cfg.ban_duration_s;
    }
    if (duration_s > g_cfg.ban_duration_max_s && g_cfg.ban_duration_max_s > 0)
        duration_s = g_cfg.ban_duration_max_s;

    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t **pp = &g_ban_tab[ban_hash(p)];
    ban_ent_t *e = NULL;
    while (*pp) {
        if (strcmp((*pp)->ip, p) == 0) { e = *pp; break; }
        pp = &(*pp)->next;
    }
    uint64_t now = nsbc_now_ms();
    if (!e) {
        e = calloc(1, sizeof(*e));
        if (!e) {
            pthread_mutex_unlock(&g_ban_lock);
            c->io_printf(c->io_ud, "ERR oom\n");
            return NSBC_ERR;
        }
        if (g_ban_count >= BAN_MAX_ENTRIES) {
            /* 满表驱逐过期项 —— 锁内调 ban_sweep_expired 不安全（已经持锁，自己做一遍） */
            int freed = 0;
            for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
                pp = &g_ban_tab[b];
                while (*pp) {
                    ban_ent_t *x = *pp;
                    if (x->ban_until <= now) {
                        *pp = x->next;
                        free(x);
                        --g_ban_count;
                        ++freed;
                    } else {
                        pp = &x->next;
                    }
                }
            }
            if (freed == 0) {
                pthread_mutex_unlock(&g_ban_lock);
                c->io_printf(c->io_ud, "ERR ban table full, no expired entries\n");
                free(e);
                return NSBC_ERR;
            }
        }
        strncpy(e->ip, p, sizeof(e->ip) - 1);
        e->win_start = now;
        e->fails = g_cfg.authfail_threshold + 1; /* 人为超过 threshold：确保 ban_clear_counts 不会提前解除 */
        *pp = e;
        ++g_ban_count;
    }

    /* 设 ban_until：取 max(现状, now+duration)，不削短已有的 auto-ban 时间 */
    uint64_t target = now + (uint64_t)duration_s * 1000;
    if (target > e->ban_until)
        e->ban_until = target;
    e->ban_reason |= BAN_REASON_MANUAL;
    e->last_act = now;
    pthread_mutex_unlock(&g_ban_lock);

    log_info("security", "ban.add ip=%s duration_s=%ld until_s=%llu reason=MANUAL(0x%x)",
             p, duration_s,
             (unsigned long long) (e->ban_until / 1000), e->ban_reason);
    c->io_printf(c->io_ud,
                 "OK security.ban.add ip=%s duration_s=%ld until_s=%llu reason=MANUAL\n",
                 p, duration_s, (unsigned long long) (target / 1000));
    return NSBC_OK;
}

static int cmd_ban_unban(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (argc < 1 || !argv[0][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.ban.unban <ip>\n");
        return NSBC_ERR;
    }
    /* OAM 框架 argv 有两种布局：
     *   echo "security.ban.unban 1.2.3.4" | nc → argv[0]="security.ban.unban 1.2.3.4"
     *   或分参数模式                              → argv[0]="security.ban.unban", argv[1]="1.2.3.4"
     * 先按粘合格式剥前缀，剥完空则 fallback 到 argv[1] */
    char ip[INET6_ADDRSTRLEN * 2];
    const char *cmd = "security.ban.unban";
    size_t cmdlen = strlen(cmd);
    if (strncmp(argv[0], cmd, cmdlen) == 0) {
        snprintf(ip, sizeof(ip), "%s", argv[0] + cmdlen);
    } else {
        snprintf(ip, sizeof(ip), "%s", argv[0]);
    }
    /* trim 空白 */
    char *p = ip;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    size_t ilen = strlen(p);
    while (ilen > 0 && (p[ilen-1] == ' ' || p[ilen-1] == '\t' ||
                        p[ilen-1] == '\r' || p[ilen-1] == '\n'))
        p[--ilen] = '\0';
    if (!p[0] && argc >= 2 && argv[1] && argv[1][0]) {
        /* fallback：分参数模式的第二个参数 */
        p = argv[1];
        ilen = strlen(p);
        while (ilen > 0 && (p[ilen-1] == ' ' || p[ilen-1] == '\t' ||
                            p[ilen-1] == '\r' || p[ilen-1] == '\n'))
            p[--ilen] = '\0';
    }
    if (!p[0]) {
        c->io_printf(c->io_ud, "ERR ip empty after trim\n");
        return NSBC_ERR;
    }
    pthread_mutex_lock(&g_ban_lock);
    ban_ent_t **pp = &g_ban_tab[ban_hash(p)];
    int removed = 0;
    while (*pp) {
        if (strcmp((*pp)->ip, p) == 0) {
            ban_ent_t *e = *pp;
            *pp = e->next;
            free(e);
            --g_ban_count;
            ++removed;
        } else {
            pp = &(*pp)->next;
        }
    }
    pthread_mutex_unlock(&g_ban_lock);
    if (removed) {
        log_notice("security", "unban ip=%s (via OAM, entry cleared)", p);
        c->io_printf(c->io_ud, "OK security.ban.unban ip=%s removed=%d\n",
                     p, removed);
        return NSBC_OK;
    }
    c->io_printf(c->io_ud, "ERR security.ban.unban ip=%s not found\n", p);
    return NSBC_ERR;
}

static int cmd_ban_clear(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    ban_clear_all();
    log_warn("security", "ban table cleared (via OAM)");
    c->io_printf(c->io_ud, "OK security.ban.clear table emptied\n");
    return NSBC_OK;
}

/* ==================================================================
 * OAM 命令：静态黑名单管理（Web 安全中心 ↔ C 核心同步链路）
 *   security.blacklist.list           列出 CIDR + UA 规则（L1 诊断）
 *   security.blacklist.reload <json>  Web DB 全量替换（L2，同 profiles.reload 模式）
 * ==================================================================*/
static int cmd_bl_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;

    /* 锁内整表快照到堆，锁外输出——io_printf 走网络 send，
     * 禁止持 g_bl_rwlock（SIP 热路径的 check 在等读锁）。 */
    bl_cidr_t *sc = calloc(BL_CIDR_MAX, sizeof(*sc));
    bl_ua_t   *su = calloc(BL_UA_MAX, sizeof(*su));
    if (!sc || !su) {
        free(sc); free(su);
        c->io_printf(c->io_ud, "ERR security.blacklist.list: oom\n");
        return NSBC_ERR;
    }
    int nc, nu;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    memcpy(sc, g_deny_cidr, sizeof(g_deny_cidr));
    nc = g_deny_cidr_n;
    memcpy(su, g_deny_ua, sizeof(g_deny_ua));
    nu = g_deny_ua_n;
    pthread_rwlock_unlock(&g_bl_rwlock);

    for (int i = 0; i < nc; ++i)
        c->io_printf(c->io_ud,
                     "cidr idx=%d value=%s enabled=%d comment=%s\n",
                     i + 1, sc[i].value, sc[i].enabled ? 1 : 0,
                     sc[i].comment[0] ? sc[i].comment : "-");
    for (int i = 0; i < nu; ++i)
        c->io_printf(c->io_ud,
                     "ua idx=%d value=%s enabled=%d comment=%s\n",
                     i + 1, su[i].pattern, su[i].enabled ? 1 : 0,
                     su[i].comment[0] ? su[i].comment : "-");
    free(sc);
    free(su);

    c->io_printf(c->io_ud, "blacklists cidr=%d ua=%d\n", nc, nu);
    return NSBC_OK;
}

static int cmd_bl_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (argc < 2 || !argv[1][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.blacklist.reload <json>\n");
        return NSBC_ERR;
    }
    if (strlen(argv[1]) > 256 * 1024) {
        c->io_printf(c->io_ud, "ERR json too large (max 262144)\n");
        return NSBC_ERR;
    }
    char err[256] = {0};
    if (security_blacklist_reload_json(argv[1], err, sizeof(err)) != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR security.blacklist.reload: %s\n",
                     err[0] ? err : "invalid");
        return NSBC_ERR;
    }
    int nc, nu;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    nc = g_deny_cidr_n;
    nu = g_deny_ua_n;
    pthread_rwlock_unlock(&g_bl_rwlock);
    c->io_printf(c->io_ud,
                 "OK security.blacklist.reload loaded cidr=%d ua=%d\n", nc, nu);
    return NSBC_OK;
}

/* security.cfg.reload —— 从 YAML 重新加载 fail2ban 五维配置（手动种子刷新）。
 * Web 推送全量配置时走 security.blacklist.reload 的 JSON 顶级字段，
 * 本命令仅用于手动触发 YAML 种子重读场景（OAM L2）。 */
static int cmd_cfg_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv;
    struct nsbc_ctx *ctx = (struct nsbc_ctx *)ud;
    if (!ctx || !ctx->cfg) {
        c->io_printf(c->io_ud, "ERR no cfg ctx\n");
        return NSBC_ERR;
    }
    long v;
    const char *s = NULL;

    cfg_get_bool(ctx->cfg, "security.auto_ban", &g_cfg.auto_ban, NULL);
    cfg_get_bool(ctx->cfg, "security.block_on_register", &g_cfg.block_on_register, NULL);
    cfg_get_bool(ctx->cfg, "security.block_on_invite", &g_cfg.block_on_invite, NULL);

    if (cfg_get_int(ctx->cfg, "security.authfail_threshold", &v, NULL) == NSBC_OK
            && v >= 1 && v <= 1000) g_cfg.authfail_threshold = (int)v;
    if (cfg_get_int(ctx->cfg, "security.authfail_window_s", &v, NULL) == NSBC_OK
            && v >= 1 && v <= 86400) g_cfg.authfail_window_s = (int)v;
    if (cfg_get_int(ctx->cfg, "security.ban_duration_s", &v, NULL) == NSBC_OK
            && v >= 1 && v <= 604800) g_cfg.ban_duration_s = (int)v;
    if (cfg_get_int(ctx->cfg, "security.ban_duration_max_s", &v, NULL) == NSBC_OK
            && v >= 0 && v <= 604800) g_cfg.ban_duration_max_s = (int)v;
    if (cfg_get_int(ctx->cfg, "security.ratelimit_regs", &v, NULL) == NSBC_OK
            && v >= 0 && v <= 100000) g_cfg.ratelimit_regs = (int)v;
    if (cfg_get_int(ctx->cfg, "security.ratelimit_window_s", &v, NULL) == NSBC_OK
            && v >= 1 && v <= 3600) g_cfg.ratelimit_window_s = (int)v;

    if (cfg_get_str(ctx->cfg, "security.blacklist_cidrs", &s, NULL) == NSBC_OK && s && s[0])
        snprintf(g_cfg.blacklist_cidrs, sizeof(g_cfg.blacklist_cidrs), "%s", s);
    if (cfg_get_str(ctx->cfg, "security.ua_blacklist", &s, NULL) == NSBC_OK && s && s[0])
        snprintf(g_cfg.ua_blacklist, sizeof(g_cfg.ua_blacklist), "%s", s);
    if (cfg_get_str(ctx->cfg, "security.deny_cidr_file", &s, NULL) == NSBC_OK && s && s[0])
        cfg_resolve_path(ctx->cfg, s, g_cfg.deny_cidr_file, sizeof(g_cfg.deny_cidr_file));
    if (cfg_get_str(ctx->cfg, "security.allow_cidr_file", &s, NULL) == NSBC_OK && s && s[0])
        cfg_resolve_path(ctx->cfg, s, g_cfg.allow_cidr_file, sizeof(g_cfg.allow_cidr_file));

    /* geoip 文件重新加载 —— bl_seed_from_cfg 会整体替换 deny/allow 表，
     * 所以必须在之后追加 geoip */
    bl_seed_from_cfg();
    {
        char err[256] = {0};
        if (g_cfg.deny_cidr_file[0]) {
            int nr = security_geoip_load_file(g_cfg.deny_cidr_file, BL_KIND_DENY, err, sizeof(err));
            if (nr < 0) log_warn("security", "cfg.reload geoip deny fail: %s", err);
        }
        if (g_cfg.allow_cidr_file[0]) {
            int nr = security_geoip_load_file(g_cfg.allow_cidr_file, BL_KIND_ALLOW, err, sizeof(err));
            if (nr < 0) log_warn("security", "cfg.reload geoip allow fail: %s", err);
        }
    }

    c->io_printf(c->io_ud,
                 "OK security.cfg.reload auto_ban=%d thr=%d win=%ds ban=%ds "
                 "rl_regs=%d rl_win=%ds\n",
                 g_cfg.auto_ban, g_cfg.authfail_threshold, g_cfg.authfail_window_s,
                 g_cfg.ban_duration_s, g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s);
    log_info("security", "cfg.reload: auto_ban=%d thr=%d win=%ds ban=%ds rl_regs=%d rl_win=%ds",
             g_cfg.auto_ban, g_cfg.authfail_threshold, g_cfg.authfail_window_s,
             g_cfg.ban_duration_s, g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s);
    return NSBC_OK;
}

/* ==== GeoIP OAM 命令 ==== */
/* security.geoip.load_deny  <path>     追加加载 deny CIDR 批量文件（如 spamhaus DROP） */
/* security.geoip.load_allow <path>     追加加载 allow CIDR 批量文件（如中国 IP 白名单） */
/* security.geoip.reload               bl_seed + 所有 geoip 文件（cfg + 默认种子） */
/* security.geoip.list                 当前 deny/allow CIDR 计数 + allowlist 模式开关 */

static int cmd_geoip_load_deny(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (argc < 2 || !argv[1][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.geoip.load_deny <file>\n");
        return NSBC_ERR;
    }
    char err[256] = {0};
    int nr = security_geoip_load_file(argv[1], BL_KIND_DENY, err, sizeof(err));
    if (nr < 0) {
        c->io_printf(c->io_ud, "ERR geoip deny load: %s\n", err);
        return NSBC_ERR;
    }
    c->io_printf(c->io_ud, "OK geoip deny loaded %d from %s (deny_total=%d)\n",
                 nr, argv[1], g_deny_cidr_n);
    return NSBC_OK;
}

static int cmd_geoip_load_allow(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (argc < 2 || !argv[1][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.geoip.load_allow <file>\n");
        return NSBC_ERR;
    }
    char err[256] = {0};
    int nr = security_geoip_load_file(argv[1], BL_KIND_ALLOW, err, sizeof(err));
    if (nr < 0) {
        c->io_printf(c->io_ud, "ERR geoip allow load: %s\n", err);
        return NSBC_ERR;
    }
    c->io_printf(c->io_ud, "OK geoip allow loaded %d from %s (allow_total=%d, allowlist_mode=%s)\n",
                 nr, argv[1], g_allow_cidr_n, g_allow_cidr_n > 0 ? "ON" : "OFF");
    return NSBC_OK;
}

static int cmd_geoip_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;

    /* bl_seed_from_cfg 会整体替换 deny/allow 表，geoip 文件追加在后 */
    bl_seed_from_cfg();
    char err[256] = {0};
    int total_deny = 0, total_allow = 0;

    if (g_cfg.deny_cidr_file[0]) {
        int nr = security_geoip_load_file(g_cfg.deny_cidr_file, BL_KIND_DENY, err, sizeof(err));
        if (nr >= 0) total_deny += nr;
        else c->io_printf(c->io_ud, "WRN geoip deny(%s): %s\n", g_cfg.deny_cidr_file, err);
    }
    if (g_cfg.allow_cidr_file[0]) {
        int nr = security_geoip_load_file(g_cfg.allow_cidr_file, BL_KIND_ALLOW, err, sizeof(err));
        if (nr >= 0) total_allow += nr;
        else c->io_printf(c->io_ud, "WRN geoip allow(%s): %s\n", g_cfg.allow_cidr_file, err);
    } else {
        /* 默认种子兜底 */
        const char *home = getenv("NSBC_HOME");
        if (!home || !home[0]) home = ".";
        char seed[512];
        snprintf(seed, sizeof(seed), "%s/geo/cn_cidrs.txt", home);
        FILE *f = fopen(seed, "r");
        if (f) {
            fclose(f);
            int nr = security_geoip_load_file(seed, BL_KIND_ALLOW, err, sizeof(err));
            if (nr >= 0) total_allow += nr;
        }
    }

    c->io_printf(c->io_ud,
                 "OK geoip.reload: seed deny=%d allow=%d | geoip deny_added=%d allow_added=%d | "
                 "allowlist_mode=%s (total deny=%d allow=%d cap=%d each)\n",
                 0, 0, total_deny, total_allow,
                 g_allow_cidr_n > 0 ? "ON" : "OFF",
                 g_deny_cidr_n, g_allow_cidr_n, BL_CIDR_MAX);
    return NSBC_OK;
}

static int cmd_geoip_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    int deny_n = g_deny_cidr_n, allow_n = g_allow_cidr_n;
    pthread_rwlock_unlock(&g_bl_rwlock);

    c->io_printf(c->io_ud,
                 "geoip status:\n"
                 "  deny CIDRs total : %d / %d\n"
                 "  allow CIDRs total: %d / %d\n"
                 "  allowlist mode   : %s\n"
                 "  cfg deny_file    : %s\n"
                 "  cfg allow_file   : %s\n"
                 "  fence_mode       : %s\n",
                 deny_n,  BL_CIDR_MAX,
                 allow_n, BL_CIDR_MAX,
                 allow_n > 0 ? "ON (non-whitelist IPs SILENT DROP)" : "OFF (all IPs accepted)",
                 g_cfg.deny_cidr_file[0]  ? g_cfg.deny_cidr_file  : "-",
                 g_cfg.allow_cidr_file[0] ? g_cfg.allow_cidr_file : "-",
                 __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED) ? "security" : "performance");
    return NSBC_OK;
}
static int security_init(struct nsbc_ctx *ctx)
{
    /* 默认值全量内置（零配置可用，分发场景不依赖 YAML）：
     * 静态黑名单默认启用但列表为空 → 无影响；
     * 动态封禁默认启用：60s 窗口内 5 次认证失败 → 封 1 小时。 */
    memset(&g_cfg, 0, sizeof(g_cfg));
    g_cfg.block_on_register = 1;
    g_cfg.block_on_invite = 1;
    g_cfg.auto_ban = 1;
    g_cfg.authfail_threshold = 5;
    g_cfg.authfail_window_s = 60;
    g_cfg.ban_duration_s = 3600;
    g_cfg.ban_duration_max_s = 7 * 86400;  /* 递进封禁上限默认 7 天 */
    g_cfg.ratelimit_regs = 20;
    g_cfg.ratelimit_window_s = 60;
    g_cfg.ratelimit_invites = 30;   /* 被动：INVITE/REGISTER txn slab 分配失败阈值 */
    g_cfg.ratelimit_invites_active = 20;  /* 主动：per-IP 每秒新 INVITE 阈值 */
    g_cfg.fence_mode = 1;          /* NIP：默认 security 模式（完整围栏） */
    g_cfg.method_blocked = 0;      /* 默认不禁任何 SIP method */
    __atomic_store_n(&g_fence_mode, 1, __ATOMIC_RELAXED);    /* atomic 同步内存态 */
    __atomic_store_n(&g_method_blocked, 0, __ATOMIC_RELAXED);

    if (ctx && ctx->cfg) {
        long v;
        const char *s = NULL;
        cfg_get_bool(ctx->cfg, "security.block_on_register",
                     &g_cfg.block_on_register, NULL);
        cfg_get_bool(ctx->cfg, "security.block_on_invite",
                     &g_cfg.block_on_invite, NULL);
        cfg_get_bool(ctx->cfg, "security.auto_ban", &g_cfg.auto_ban, NULL);
        if (cfg_get_str(ctx->cfg, "security.blacklist_cidrs", &s, NULL)
                == NSBC_OK && s && s[0]) {
            snprintf(g_cfg.blacklist_cidrs, sizeof(g_cfg.blacklist_cidrs),
                     "%s", s);
        }
        if (cfg_get_str(ctx->cfg, "security.ua_blacklist", &s, NULL)
                == NSBC_OK && s && s[0]) {
            snprintf(g_cfg.ua_blacklist, sizeof(g_cfg.ua_blacklist), "%s", s);
        }
        if (cfg_get_str(ctx->cfg, "security.deny_cidr_file", &s, NULL)
                == NSBC_OK && s && s[0]) {
            cfg_resolve_path(ctx->cfg, s, g_cfg.deny_cidr_file, sizeof(g_cfg.deny_cidr_file));
        }
        if (cfg_get_str(ctx->cfg, "security.allow_cidr_file", &s, NULL)
                == NSBC_OK && s && s[0]) {
            cfg_resolve_path(ctx->cfg, s, g_cfg.allow_cidr_file, sizeof(g_cfg.allow_cidr_file));
        }
        if (cfg_get_int(ctx->cfg, "security.authfail_threshold", &v,
                        NULL) == NSBC_OK && v >= 1 && v <= 1000)
            g_cfg.authfail_threshold = (int)v;
        if (cfg_get_int(ctx->cfg, "security.authfail_window_s", &v,
                        NULL) == NSBC_OK && v >= 1 && v <= 86400)
            g_cfg.authfail_window_s = (int)v;
        if (cfg_get_int(ctx->cfg, "security.ban_duration_s", &v,
                        NULL) == NSBC_OK && v >= 1 && v <= 604800)
            g_cfg.ban_duration_s = (int)v;
        if (cfg_get_int(ctx->cfg, "security.ratelimit_regs", &v,
                        NULL) == NSBC_OK && v >= 1 && v <= 1000)
            g_cfg.ratelimit_regs = (int)v;
        if (cfg_get_int(ctx->cfg, "security.ratelimit_window_s", &v,
                        NULL) == NSBC_OK && v >= 1 && v <= 3600)
            g_cfg.ratelimit_window_s = (int)v;
        if (cfg_get_int(ctx->cfg, "security.ratelimit_invites", &v,
                        NULL) == NSBC_OK && v >= 0 && v <= 100000)
            g_cfg.ratelimit_invites = (int)v;
        if (cfg_get_int(ctx->cfg, "security.ratelimit_invites_active", &v,
                        NULL) == NSBC_OK && v >= 0 && v <= 100000)
            g_cfg.ratelimit_invites_active = (int)v;
    }

    /* 静态黑名单 YAML 种子（Web 推送 security.blacklist.reload 到达前生效；
     * 推送后以 web.db 为准——文档 §6：数据库为准，YAML 仅启动加载/fallback） */
    bl_seed_from_cfg();

    /* GeoIP 批量 CIDR 文件（spamhaus DROP / 中国 IP 白名单等大列表）
     * 必须在 bl_seed_from_cfg 之后 —— 后者会整体替换 deny/allow 表。
     * 加载是追加式的：YAML 种子在前（优先匹配），geoip 文件在后（兜底）。
     *
     * allow CIDR 白名单强制模式：g_allow_cidr_n > 0 → 不在白名单里的 IP 一律 silent drop
     * 默认行为：如果 YAML 没配 allow_cidr_file，但仓库默认种子存在就自动加载 →
     * 公网部署装完 nsbcd 自动启用中国大陆 IP 白名单，零运维即可防御全球扫描器。 */
    {
        char err[256] = {0};
        int nr;
        if (g_cfg.deny_cidr_file[0]) {
            nr = security_geoip_load_file(g_cfg.deny_cidr_file, BL_KIND_DENY, err, sizeof(err));
            if (nr < 0) log_warn("security", "geoip deny load fail: %s", err);
        }
        if (g_cfg.allow_cidr_file[0]) {
            nr = security_geoip_load_file(g_cfg.allow_cidr_file, BL_KIND_ALLOW, err, sizeof(err));
            if (nr < 0) log_warn("security", "geoip allow load fail: %s", err);
        } else {
            /* ---- 默认种子兜底：NSBC_HOME/geo/cn_cidrs.txt 存在就自动加载 ----
             * 零配置部署友好 —— 二进制旁边放 geo/cn_cidrs.txt 就自动启用 CN IP 白名单。
             * 优先级：YAML allow_cidr_file > 默认种子 > 不加载（g_allow_cidr_n=0 → 不过滤） */
            const char *home = getenv("NSBC_HOME");
            if (!home || !home[0]) home = ".";
            char seed[512];
            snprintf(seed, sizeof(seed), "%s/geo/cn_cidrs.txt", home);
            FILE *f = fopen(seed, "r");
            if (f) {
                fclose(f);
                nr = security_geoip_load_file(seed, BL_KIND_ALLOW, err, sizeof(err));
                if (nr < 0)
                    log_warn("security", "geoip default cn seed load fail: %s", err);
                else
                    log_info("security", "geoip: auto-loaded %d CN CIDRs from %s", nr, seed);
            } else {
                log_info("security", "geoip: no allow_cidr_file configured, "
                         "default cn seed not found at %s — allowlist mode OFF "
                         "(all IPs accepted, only deny CIDRs block)", seed);
            }
        }
    }

    int rc = b2b_register_hook_add(sec_reg_cb, &g_cfg);
    log_info("security", "init: b2b_register_hook_add rc=%d (hook=%s)",
             rc, rc == NSBC_OK ? "ok" : "full/dup");
    int grc = b2b_guard_hook_add(sec_guard_cb, NULL);
    log_info("security", "init: b2b_guard_hook_add rc=%d", grc);

    /* OAM 命令（Web 封禁管理 + 静态黑名单同步 + 配置 reload + GeoIP 批量 CIDR 加载）——CCMD 统一注册表
     * （media_bug 同模式）。list=L1 监控可读；unban/clear/reload/geoip=L2 管理员。 */
    cmd_reg_t *creg = obs_control_get_cmd_reg();
    if (creg) {
        const cmd_desc_t descs[] = {
            { "security.ban.list",  "list ban/watch entries [ip-substring]",
              "security", CMD_L1_MONITOR, cmd_ban_list,  NULL },
            { "security.ban.add",    "manually ban ip [duration_s], skip fail2ban threshold",
              "security", CMD_L2_ADMIN,   cmd_ban_add,   NULL },
            { "security.ban.unban", "unban ip (clear entry)",
              "security", CMD_L2_ADMIN,   cmd_ban_unban, NULL },
            { "security.ban.clear", "clear whole ban table",
              "security", CMD_L2_ADMIN,   cmd_ban_clear, NULL },
            { "security.blacklist.list",   "list static blacklist (cidr+ua)",
              "security", CMD_L1_MONITOR, cmd_bl_list,   NULL },
            { "security.blacklist.reload", "reload static blacklist from JSON (Web push)",
              "security", CMD_L2_ADMIN,   cmd_bl_reload, NULL },
            { "security.cfg.reload",       "reload fail2ban config from YAML",
              "security", CMD_L2_ADMIN,   cmd_cfg_reload, ctx },
            /* GeoIP 批量 CIDR —— 应用层 ipset 替代：allowlist 模式默认启用中国 IP 白名单 */
            { "security.geoip.load_deny",  "append deny CIDR bulk file (e.g. spamhaus drop)",
              "security", CMD_L2_ADMIN,   cmd_geoip_load_deny,  NULL },
            { "security.geoip.load_allow", "append allow CIDR bulk file (e.g. CN IP whitelist)",
              "security", CMD_L2_ADMIN,   cmd_geoip_load_allow, NULL },
            { "security.geoip.reload",     "reload bl_seed + all geoip files (cfg + default seed)",
              "security", CMD_L2_ADMIN,   cmd_geoip_reload,     NULL },
            { "security.geoip.list",       "geoip status: deny/allow counts + allowlist mode",
              "security", CMD_L1_MONITOR, cmd_geoip_list,       NULL },
        };
        for (size_t i = 0; i < sizeof(descs) / sizeof(descs[0]); ++i)
            log_info("security", "cmd_register('%s') rc=%d", descs[i].name,
                     cmd_register(creg, &descs[i]));
    } else {
        log_warn("security", "cmd registry null — ban mgmt cmds unavailable");
    }

    log_info("security",
             "auto-ban %s (threshold=%d window=%ds duration=%ds) "
             "blacklist='%s' ua_blacklist='%s'",
             g_cfg.auto_ban ? "on" : "off", g_cfg.authfail_threshold,
             g_cfg.authfail_window_s, g_cfg.ban_duration_s,
             g_cfg.blacklist_cidrs[0] ? g_cfg.blacklist_cidrs : "-",
             g_cfg.ua_blacklist[0] ? g_cfg.ua_blacklist : "-");
    return (rc == NSBC_OK && grc == NSBC_OK) ? 0 : -1;
}

static void security_fini(struct nsbc_ctx *ctx)
{
    (void)ctx;
    b2b_register_hook_rm(sec_reg_cb, &g_cfg);
    b2b_guard_hook_rm(sec_guard_cb, NULL);
    cmd_reg_t *creg = obs_control_get_cmd_reg();
    if (creg) {
        cmd_unregister(creg, "security.ban.list");
        cmd_unregister(creg, "security.ban.add");
        cmd_unregister(creg, "security.ban.unban");
        cmd_unregister(creg, "security.ban.clear");
        cmd_unregister(creg, "security.blacklist.list");
        cmd_unregister(creg, "security.blacklist.reload");
        cmd_unregister(creg, "security.cfg.reload");
        cmd_unregister(creg, "security.geoip.load_deny");
        cmd_unregister(creg, "security.geoip.load_allow");
        cmd_unregister(creg, "security.geoip.reload");
        cmd_unregister(creg, "security.geoip.list");
    }
    ban_clear_all();
    pthread_rwlock_wrlock(&g_bl_rwlock);
    g_deny_cidr_n = 0;
    g_deny_ua_n = 0;
    g_allow_cidr_n = 0;
    g_allow_ua_n = 0;
    bl_rebuild_indexes_locked();  /* 清空表后重建空索引 */
    pthread_rwlock_unlock(&g_bl_rwlock);
    log_info("security", "fini: hooks removed, ban table cleared");
}

/* Phase 2 模块描述符：MOD_L_FINAL=4（白皮书建议 MOD_L_LOGIC 语义别名，值用 4）
 * MOD_CAT_SECURITY 已在 module.h 枚举里。
 * NSBC_MOD0_CAT：零模块依赖变体（b2bua/registrar 是核心代码非模块，
 * 依赖写 "b2bua" 会让 configure 的依赖校验报 not enabled）。 */
/* deps: oam(必须先 init 创建 cmd_reg), signaling(依赖 b2bua hooks) */
static const char *security_deps[] = {"oam", "signaling", NULL};
NSBC_MOD_CAT(security, 1, MOD_L_FINAL, MOD_F_REQUIRED, MOD_CAT_SECURITY,
             security_deps, security_init, NULL, NULL, security_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
