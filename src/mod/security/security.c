/*
 * NSBC Security — 静态围栏快索引、SIP 准入钩子与模块生命周期
 * （Web JSON/YAML 持久化见 sec_yaml.c；动态封禁/GeoIP 见 sec_fail2ban.c；OAM 命令见 sec_oam.c）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE   /* strcasestr（UA 大小写不敏感子串匹配） */
#endif

#include "sec_internal.h"
#include "app_ctx.h"
#include "module.h"
#include "b2bua.h"
#include "cfg.h"
#include "obs.h"
#include "log.h"
#include "sip_msg.h"        /* sip_hdr_get / SIP_H_USER_AGENT（REGISTER 入口取 UA） */

/* signaling.c：WS 桥的 AF_UNSPEC src（hidden ws_conn*）→ 真实对端 sockaddr。
 * WS/WSS 入向围栏必须用真实客户端 IP，否则 allow CIDR 维度恒 miss → 静默丢弃。 */
extern int sig_ws_src_real_sa(const nsbc_sa_t *src, nsbc_sa_t *out);
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 模块内共享全局与内部原语短名映射（仅限 src/mod/security/ 编译单元内） */
#define g_cfg                     g_sec_cfg
#define g_yaml_path               g_sec_yaml_path
#define g_deny_cidr               g_sec_deny_cidr
#define g_deny_cidr_n             g_sec_deny_cidr_n
#define g_deny_ua                 g_sec_deny_ua
#define g_deny_ua_n               g_sec_deny_ua_n
#define g_deny_called             g_sec_deny_called
#define g_deny_called_n           g_sec_deny_called_n
#define g_deny_caller             g_sec_deny_caller
#define g_deny_caller_n           g_sec_deny_caller_n
#define g_allow_cidr              g_sec_allow_cidr
#define g_allow_cidr_n            g_sec_allow_cidr_n
#define g_allow_ua                g_sec_allow_ua
#define g_allow_ua_n              g_sec_allow_ua_n
#define g_allow_called            g_sec_allow_called
#define g_allow_called_n          g_sec_allow_called_n
#define g_allow_caller            g_sec_allow_caller
#define g_allow_caller_n          g_sec_allow_caller_n
#define g_bl_rwlock               g_sec_bl_rwlock
#define g_fence_mode              g_sec_fence_mode
#define g_method_blocked          g_sec_method_blocked
#define g_deny_index              g_sec_deny_index
#define g_allow_index             g_sec_allow_index
#define g_ban_lock                g_sec_ban_lock
#define g_ban_tab                 g_sec_ban_tab
#define g_ban_count               g_sec_ban_count
#define ipv4_to_uint32            sec__ipv4_to_uint32
#define sa_to_ip_str              sec__sa_to_ip_str
#define bl_parse_cidr             sec__bl_parse_cidr
#define bl_index_find_v4          sec__bl_index_find_v4
#define bl_index_find_v6          sec__bl_index_find_v6
#define bl_rebuild_indexes_locked sec__bl_rebuild_indexes_locked
#define security_cfg_save_yaml    sec__cfg_save_yaml
#define bl_seed_from_cfg          sec__bl_seed_from_cfg
#define ban_hash                  sec__ban_hash
#define ban_duration_for_strikes  sec__ban_duration_for_strikes
#define ban_is_private_ip         sec__ban_is_private_ip
#define ban_is_banned             sec__ban_is_banned
#define ban_note_fail             sec__ban_note_fail
#define ban_note_reg_req          sec__ban_note_reg_req
#define ban_note_inv_count        sec__ban_note_inv_count
#define ban_clear_counts          sec__ban_clear_counts
#define ban_note_success          sec__ban_note_success
#define ban_clear_all             sec__ban_clear_all
#define ip_in_allowlist           sec__ip_in_allowlist
#define ip_in_deny_cidr           sec__ip_in_deny_cidr

/* === 全局配置（init 时从 YAML 加载；简化骨架：默认全 0）=== */
security_cfg_t g_cfg;

/* REQ-EXT-API-005: 主配置 YAML 路径（security_set_yaml_path 注入；
 * security_blacklist.reload 成功后把 fail2ban/fence 参数写回这里） */
char g_yaml_path[PATH_MAX] = {0};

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
int ipv4_to_uint32(const char *ip_str, uint32_t *out)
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
/* 复杂度说明（附录 B-3）：本函数只查 cfg->blacklist_cidrs（逗号分隔字符串，上限 1024B），
 * 内部 snprintf 拷贝 + strtok_r 切分 + 每 token parse_cidr（inet_pton）线性遍历，非链表 strcmp；
 * N 为字符串内 CIDR 条数（通常几条到几十条）。security_is_blocked 已通过原子判空把
 * 「blacklist_cidrs 为空」隔离在快路径之外，只有非空且 block_on_* 启用时才进入本慢路径。 */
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
void sa_to_ip_str(const nsbc_sa_t *sa, char *out, size_t outsz)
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


/* deny + allow 两套独立表（原子替换：wrlock 换指针时整表 memcpy 一次完成） */
bl_cidr_t  g_deny_cidr[BL_CIDR_MAX];
int        g_deny_cidr_n;
bl_ua_t    g_deny_ua[BL_UA_MAX];
int        g_deny_ua_n;
bl_prefix_t g_deny_called[BL_PREFIX_MAX];
int        g_deny_called_n;
bl_prefix_t g_deny_caller[BL_PREFIX_MAX];
int        g_deny_caller_n;

bl_cidr_t  g_allow_cidr[BL_CIDR_MAX];
int        g_allow_cidr_n;
bl_ua_t    g_allow_ua[BL_UA_MAX];
int        g_allow_ua_n;
bl_prefix_t g_allow_called[BL_PREFIX_MAX];
int        g_allow_called_n;
bl_prefix_t g_allow_caller[BL_PREFIX_MAX];
int        g_allow_caller_n;

pthread_rwlock_t g_bl_rwlock = PTHREAD_RWLOCK_INITIALIZER;

/* fence_mode / method_blocked：gcc atomic 内置，热路径零锁 */
int      g_fence_mode = 1;    /* 1=security（默认完整检查） */
uint32_t g_method_blocked = 0; /* 默认空（禁 method 由 Web 配） */

/* 解析 CIDR（v4/v6，"a.b.c.d[/p]" / "x::y[/p]"）。
 * 缺省 prefix：v4=32 / v6=128（单 IP 精确匹配）。
 * prefix 段必须是纯数字（防 "10.0.0.0/abc"→atoi=0 匹配全网的误杀）。
 * 返回 0=OK，-1=格式错。 */
int bl_parse_cidr(const char *str, int *out_fam,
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
        /* 拒绝空白/正负号/尾随垃圾/多个斜杠；数值提前判 >128 防 atoi 溢出变负或 /0 */
        int pv = 0;
        for (const char *q = p; *q; ++q) {
            if (*q < '0' || *q > '9') return -1;
            pv = pv * 10 + (*q - '0');
            if (pv > 128) return -1;
        }
        prefix = pv;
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
        uint32_t mask = (prefix == 0) ? 0u : (~0u << (32 - prefix));
        net[0] &= mask;   /* 主机位清零，保证快索引按 net[0] 二分一致 */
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
        for (int i = 0; i < 4; ++i) {
            int bits = prefix - i * 32;
            uint32_t m = (bits >= 32) ? 0xFFFFFFFFu : (bits <= 0) ? 0u : (~0u << (32 - bits));
            net[i] &= m;   /* 主机位清零 */
        }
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


bl_fast_index_t  g_deny_index;    /* deny CIDR 快索引 */
bl_fast_index_t  g_allow_index;   /* allow CIDR 快索引 */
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
 * 调用方须持 g_bl_rwlock 读锁（ptrs 指向可变的 g_deny_cidr/g_allow_cidr）
 * 返回 1=命中，0=未命中 */
int bl_index_find_v4(const bl_fast_index_t *idx, uint32_t ip_host)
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
int bl_index_find_v6(const bl_fast_index_t *idx, const uint32_t ip_host[4])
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
void bl_rebuild_indexes_locked(void)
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

    /* === deny CIDR 快索引查找（rdlock 保护：快表 ptrs 指向 g_deny_cidr，
     * reload/geoip_load_file 写端持 g_bl_rwlock wrlock 重建并原地改数组，
     * 读者必须持 rdlock 防止指针数组与规则 net 被写者撕裂） === */
    if (ctx->src && ctx->src->sa_family != AF_UNSPEC && g_deny_cidr_n > 0) {
        char ip_s[INET6_ADDRSTRLEN] = {0};
        const struct sockaddr *s = ctx->src;
        if (s->sa_family == AF_INET)
            inet_ntop(AF_INET, &((const struct sockaddr_in *)s)->sin_addr, ip_s, sizeof(ip_s));
        if (!ban_is_private_ip(ip_s)) {
            int denied = 0;
            pthread_rwlock_rdlock(&g_bl_rwlock);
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
            pthread_rwlock_unlock(&g_bl_rwlock);
            if (denied) { ctx->hit = BLACKLIST_IP; return; }
        }
    }

    /* === 读锁：allow 快表 + UA + 号码前缀（条目极少 O(128)，rwlock 不是瓶颈） */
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

    /* allow CIDR 快索引与 UA/号码前缀同在上方 g_bl_rwlock rdlock 内读取，与写端互斥 */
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
     * CGNAT 修复：排除 BAN_REASON_INV_FLOOD（inv flood ban 不应 block REGISTER）；
     * 显式包含 BAN_REASON_MANUAL（运维 security.ban.add 手动封禁对 REGISTER 立即生效） */
    if (cfg->auto_ban && ban_is_banned(ip, BAN_REASON_AUTH_FAIL | BAN_REASON_REG_REQ | BAN_REASON_INV_REQ | BAN_REASON_MANUAL)) {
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
        /* P2-11：多 reactor 并发调用，采样计数改线程局部；残留调试 NOTICE 降为 LOG_DEBUG */
        static _Thread_local unsigned dbg_guard_priv = 0;
        if (dbg_guard_priv++ % 256 == 0)
            llog(LOG_DEBUG, "security",
                 "sec_guard_cb src_ip='%s' ban_is_private_ip=%d",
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


static int security_init(struct nsbc_ctx *ctx)
{
    /* 默认值全量内置（零配置可用，分发场景不依赖 YAML）：
     * 静态黑名单默认启用但列表为空 → 无影响；
     * 动态封禁默认启用：60s 窗口内 5 次认证失败 → 封 1 小时。
     * P2-12：authfail_threshold/authfail_window_s/ban_duration_s 单一事实源为
     * cfg_schema.c（5 / 60 / 3600），与 Web DB schema 及 Rust unwrap_or 默认值一致；
     * conf/nsbc.yaml 里的 3 / 30 / 3600 属显式覆盖配置，不改动内置默认以免改变默认安全策略强度。 */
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
    sec__register_oam_cmds(obs_control_get_cmd_reg(), ctx);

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
    sec__unregister_oam_cmds(obs_control_get_cmd_reg());
    ban_clear_all();
    pthread_rwlock_wrlock(&g_bl_rwlock);
    g_deny_cidr_n = 0;
    g_deny_ua_n = 0;
    g_deny_called_n = 0;
    g_deny_caller_n = 0;
    g_allow_cidr_n = 0;
    g_allow_ua_n = 0;
    g_allow_called_n = 0;
    g_allow_caller_n = 0;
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
