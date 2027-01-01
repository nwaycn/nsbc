/*
 * NSBC Security — 内置动态封禁（fail2ban）、IP 限频与 GeoIP CIDR 批量加载（从 security.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "sec_internal.h"
#include "log.h"
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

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

pthread_mutex_t g_ban_lock = PTHREAD_MUTEX_INITIALIZER;
ban_ent_t *g_ban_tab[BAN_HASH_BUCKETS];
int g_ban_count;
static ban_ent_t *ban_find_locked(const char *ip);

/* === P1-1：热路径无锁封禁快照表（开放寻址 + 每槽 seqlock） ===
 * 定位：仅作「候选命中索引」。未命中直接放行（零锁、零 clock_gettime、零字符串转换）；
 * 候选命中再持 g_ban_lock 到权威 g_ban_tab 复核，彻底杜绝缓存滞后引起的误封/误放。
 * 所有 fast 表写者都在 g_ban_lock 内执行（读者完全无锁并发读）。
 * seq 约定：0=从未占用（真空槽，probe 遇到即早停）；非 0 偶数=稳定可读；奇数=写中。
 * 删除绝不把非 0 seq 清回 0（避免开放寻址空洞导致后续 probe 提前 break 漏查），
 * 而是写 family=0xFF 墓碑；插入时优先复用墓碑槽，保持探测链紧凑。 */
#define BAN_FAST_SLOTS      8192u
#define BAN_FAST_MASK       (BAN_FAST_SLOTS - 1u)
#define BAN_FAST_TOMBSTONE  0xffu
#define BAN_FAST_SYNC_MS    UINT64_C(500)   /* 兜底对账周期（捕获 sec_oam.c 直接改 g_ban_tab） */

typedef struct ban_fast_slot {
    uint32_t seq;                       /* 偏移 0，4 字节对齐 */
    uint8_t  family;                    /* AF_INET / AF_INET6 / 0xFF(墓碑) */
    uint8_t  rsv[3];                    /* 对齐填充 */
    uint64_t ban_until;                 /* 8 字节对齐 */
    uint32_t ban_reason;
    uint32_t gen;                       /* 对账代次（仅持锁写者读写，读者不读） */
    uint8_t  addr[16];                  /* 规范二进制 key：v4 取前 4 字节其余为 0，v6 存 16 字节 */
    char     ip_str[INET6_ADDRSTRLEN];  /* g_ban_tab 原始 key（命中复核 ban_find_locked 用） */
} ban_fast_slot_t;

static ban_fast_slot_t g_ban_fast[BAN_FAST_SLOTS] __attribute__((aligned(64)));
static uint32_t g_ban_fast_gen = 1u;                     /* 仅 g_ban_lock 内访问 */
static int      g_ban_fast_synced_count = 0;             /* 原子读写：上次全量对账时的 g_ban_count */
static uint64_t g_ban_fast_last_sync_ms = 0;             /* 原子读写：上次全量对账时间(ms) */

/* 从 nsbc_sa_t 提取规范二进制地址（v4-mapped 统一还原为 IPv4）。
 * 返回 AF_INET / AF_INET6；AF_UNSPEC（WS 桥隐藏地址等）或未知族返回 0。 */
static int sa_to_bin_ip(const nsbc_sa_t *sa, uint8_t addr[16])
{
    memset(addr, 0, 16);
    if (!sa) return 0;
    const struct sockaddr *s = (const struct sockaddr *)&sa->ss;
    if (s->sa_family == AF_INET) {
        const struct sockaddr_in *s4 = (const struct sockaddr_in *)s;
        memcpy(addr, &s4->sin_addr, 4);
        return AF_INET;
    }
    if (s->sa_family == AF_INET6) {
        const struct sockaddr_in6 *s6 = (const struct sockaddr_in6 *)s;
        if (IN6_IS_ADDR_V4MAPPED(&s6->sin6_addr)) {
            memcpy(addr, &s6->sin6_addr.s6_addr[12], 4);
            return AF_INET;
        }
        memcpy(addr, s6->sin6_addr.s6_addr, 16);
        return AF_INET6;
    }
    return 0;
}

/* 字符串 IP → 同一规范二进制地址（仅用于低频写者同步 / 字符串接口适配） */
static int str_to_bin_ip(const char *ip_str, uint8_t addr[16])
{
    memset(addr, 0, 16);
    if (!ip_str || !ip_str[0]) return 0;
    struct in_addr a4;
    if (inet_pton(AF_INET, ip_str, &a4) == 1) {
        memcpy(addr, &a4, 4);
        return AF_INET;
    }
    struct in6_addr a6;
    if (inet_pton(AF_INET6, ip_str, &a6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&a6)) {
            memcpy(addr, &a6.s6_addr[12], 4);
            return AF_INET;
        }
        memcpy(addr, a6.s6_addr, 16);
        return AF_INET6;
    }
    return 0;
}

static uint32_t bin_ip4_hbo(const uint8_t a[16])
{
    return ((uint32_t)a[0] << 24) | ((uint32_t)a[1] << 16) |
           ((uint32_t)a[2] << 8) | (uint32_t)a[3];
}

/* 与 ban_is_private_ip 网段逐一对应（纯整数判断，零 inet_pton） */
static int is_private_v4_fast(uint32_t ip_hbo)
{
    uint32_t o1 = (ip_hbo >> 24) & 0xffu;
    uint32_t o2 = (ip_hbo >> 16) & 0xffu;
    if (o1 == 127u) return 1;                           /* 127.0.0.0/8 loopback */
    if (o1 == 10u) return 1;                            /* 10.0.0.0/8 */
    if (o1 == 172u && (o2 & 0xf0u) == 0x10u) return 1;  /* 172.16.0.0/12 */
    if (o1 == 192u && o2 == 168u) return 1;             /* 192.168.0.0/16 */
    if (o1 == 169u && o2 == 254u) return 1;             /* 169.254.0.0/16 */
    if (o1 == 100u && (o2 & 0xc0u) == 0x40u) return 1;  /* 100.64.0.0/10 CGNAT */
    if (o1 == 0u) return 1;                             /* 0.0.0.0/8 this network */
    return 0;
}

static int is_private_v6_fast(const uint8_t a[16])
{
    static const uint8_t v6_loop[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    static const uint8_t v6_zero[16] = {0};
    if (memcmp(a, v6_loop, 16) == 0) return 1;              /* ::1 */
    if (memcmp(a, v6_zero, 16) == 0) return 1;              /* :: */
    if ((a[0] & 0xfeu) == 0xfcu) return 1;                  /* fc00::/7 */
    if (a[0] == 0xfeu && (a[1] & 0xc0u) == 0x80u) return 1; /* fe80::/10 */
    return 0;
}

/* 直接用二进制地址查 CIDR 快索引（与 ip_in_deny_cidr / ip_in_allowlist 同一索引）
 * 锁内纯内存二分：与写端 g_bl_rwlock wrlock 互斥，防索引 ptrs 指向的规则被原地改写 */
static int bin_in_cidr_index(const bl_fast_index_t *idx, int family, const uint8_t addr[16])
{
    int hit = 0;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    if (family == AF_INET) {
        hit = bl_index_find_v4(idx, bin_ip4_hbo(addr));
    } else if (family == AF_INET6) {
        uint32_t ip_host[4];
        for (int i = 0; i < 4; ++i)
            ip_host[i] = ((uint32_t)addr[i * 4] << 24) | ((uint32_t)addr[i * 4 + 1] << 16) |
                         ((uint32_t)addr[i * 4 + 2] << 8) | (uint32_t)addr[i * 4 + 3];
        hit = bl_index_find_v6(idx, ip_host);
    }
    pthread_rwlock_unlock(&g_bl_rwlock);
    return hit;
}

/* 仅在确定丢弃（打日志/首次丢弃记录）时格式化为字符串，热路径不调用 */
static void bin_to_ip_str(int family, const uint8_t addr[16], char out[INET6_ADDRSTRLEN])
{
    out[0] = '\0';
    if (family == AF_INET)
        inet_ntop(AF_INET, addr, out, INET6_ADDRSTRLEN);
    else if (family == AF_INET6)
        inet_ntop(AF_INET6, addr, out, INET6_ADDRSTRLEN);
}

static uint64_t ban_fast_hash(int family, const uint8_t addr[16])
{
    uint64_t h = UINT64_C(14695981039346656037);
    h ^= (uint8_t)family;
    h *= UINT64_C(1099511628211);
    size_t n = (family == AF_INET) ? 4u : 16u;
    for (size_t i = 0; i < n; ++i) {
        h ^= addr[i];
        h *= UINT64_C(1099511628211);
    }
    h ^= h >> 33;
    h *= UINT64_C(0xff51afd7ed558ccd);
    h ^= h >> 33;
    return h;
}

/* seqlock 写开/关：调用者必须已持 g_ban_lock（写者互斥，故读 seq 必为偶数） */
static void ban_fast_seq_begin(ban_fast_slot_t *s, uint32_t *odd_out)
{
    uint32_t s0 = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
    uint32_t odd = (s0 & 1u) ? (s0 + 2u) : (s0 + 1u);
    if (odd == 0u) odd = 1u;
    __atomic_store_n(&s->seq, odd, __ATOMIC_SEQ_CST);   /* 全屏障：后续数据写不提前 */
    *odd_out = odd;
}

static void ban_fast_seq_end(ban_fast_slot_t *s, uint32_t odd)
{
    uint32_t even = odd + 1u;
    if (even == 0u) even = 2u;   /* 保证 seq 一旦非零就永不为 0 */
    __atomic_store_n(&s->seq, even, __ATOMIC_RELEASE);
}

static void ban_fast_tombstone_locked(ban_fast_slot_t *s)
{
    uint32_t odd;
    ban_fast_seq_begin(s, &odd);
    s->family = (uint8_t)BAN_FAST_TOMBSTONE;
    s->ban_until = 0;
    ban_fast_seq_end(s, odd);
}

static void ban_fast_put_locked(int family, const uint8_t addr[16],
                                uint64_t ban_until, uint32_t reason,
                                const char *ip_str, uint32_t gen)
{
    if (family != AF_INET && family != AF_INET6) return;
    uint32_t start = (uint32_t)(ban_fast_hash(family, addr) & BAN_FAST_MASK);
    int first_tomb = -1;
    int target = -1;

    for (uint32_t i = 0; i < BAN_FAST_SLOTS; ++i) {
        uint32_t idx = (start + i) & BAN_FAST_MASK;
        ban_fast_slot_t *s = &g_ban_fast[idx];
        uint32_t s1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (s1 == 0) {   /* 真空槽：同键必不存在，落位到首个墓碑或本槽 */
            target = (first_tomb >= 0) ? first_tomb : (int)idx;
            break;
        }
        if (s1 & 1u) continue;
        int fam = s->family;
        uint8_t a[16];
        memcpy(a, s->addr, 16);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
        if (s1 != s2) continue;
        if (fam == (int)BAN_FAST_TOMBSTONE) {
            if (first_tomb < 0) first_tomb = (int)idx;
        } else if (fam == family && memcmp(a, addr, 16) == 0) {
            target = (int)idx;   /* 同键原地更新，不产生重复键 */
            break;
        }
    }
    if (target < 0) target = first_tomb;
    if (target < 0) return;      /* 极端全满无墓碑：放弃缓存不影响正确性 */

    ban_fast_slot_t *t = &g_ban_fast[target];
    uint32_t odd;
    ban_fast_seq_begin(t, &odd);
    memcpy(t->addr, addr, 16);
    t->family = (uint8_t)family;
    t->ban_until = ban_until;
    t->ban_reason = reason;
    t->gen = gen;
    snprintf(t->ip_str, sizeof(t->ip_str), "%s", ip_str ? ip_str : "");
    ban_fast_seq_end(t, odd);
}

static void ban_fast_put_ent_locked(const ban_ent_t *e)
{
    if (!e || e->ban_until == 0) return;
    uint8_t addr[16];
    int fam = str_to_bin_ip(e->ip, addr);
    if (fam != AF_INET && fam != AF_INET6) return;
    ban_fast_put_locked(fam, addr, e->ban_until, (uint32_t)e->ban_reason,
                        e->ip, g_ban_fast_gen);
}

void sec__ban_entry_sync_fast_locked(const ban_ent_t *e)
{
    ban_fast_put_ent_locked(e);
}

/* 全量对账：调用者持 g_ban_lock。
 * 先从权威表写入全部存活封禁并标记 gen，再把未命中的旧活跃槽标墓碑。
 * 全程不制造 seq=0 空洞，读者通过 seqlock 读到的每槽内容始终自洽。 */
static void ban_fast_reconcile_locked(uint64_t now_ms)
{
    uint32_t gen = ++g_ban_fast_gen;
    if (gen == 0u) gen = ++g_ban_fast_gen;

    for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
        for (ban_ent_t *e = g_ban_tab[b]; e; e = e->next) {
            if (e->ban_until <= now_ms) continue;   /* 只缓存封禁中条目，观察期计数不占槽 */
            uint8_t addr[16];
            int fam = str_to_bin_ip(e->ip, addr);
            if (fam != AF_INET && fam != AF_INET6) continue;
            ban_fast_put_locked(fam, addr, e->ban_until, (uint32_t)e->ban_reason,
                                e->ip, gen);
        }
    }

    for (uint32_t i = 0; i < BAN_FAST_SLOTS; ++i) {
        ban_fast_slot_t *s = &g_ban_fast[i];
        uint32_t s1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (s1 == 0) continue;   /* 真空槽保持 seq=0，probe 可继续早停 */
        if (s->family != (uint8_t)BAN_FAST_TOMBSTONE && s->gen != gen)
            ban_fast_tombstone_locked(s);
    }

    __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ban_fast_last_sync_ms, now_ms, __ATOMIC_RELAXED);
}

/* 捕获 sec_oam.c 直接改 g_ban_tab 的兜底：
 * 全局 CAS 时间门闸 + trylock 非阻塞——同一窗口内全机至多一个线程尝试对账，
 * 其余线程只做一次只读原子 load 即返回（无 cacheline 争抢、零阻塞）。 */
static uint64_t g_ban_fast_next_try_ms = 0;   /* 原子读写 */

static void ban_fast_maybe_reconcile(int force)
{
    uint64_t gate_ms = force ? UINT64_C(50) : BAN_FAST_SYNC_MS;
    uint64_t now = nsbc_now_ms();
    uint64_t next_try = __atomic_load_n(&g_ban_fast_next_try_ms, __ATOMIC_RELAXED);
    if (now < next_try)
        return;
    if (!__atomic_compare_exchange_n(&g_ban_fast_next_try_ms, &next_try,
                                     now + gate_ms, 0,
                                     __ATOMIC_RELAXED, __ATOMIC_RELAXED))
        return;   /* 其他线程已抢到本窗口对账资格 */

    if (pthread_mutex_trylock(&g_ban_lock) != 0)
        return;   /* 写者持锁中：本窗口直接放弃（50ms/500ms 后再试，绝不排队自旋） */

    now = nsbc_now_ms();
    int cnt = __atomic_load_n(&g_ban_count, __ATOMIC_RELAXED);
    int synced = __atomic_load_n(&g_ban_fast_synced_count, __ATOMIC_RELAXED);
    uint64_t last = __atomic_load_n(&g_ban_fast_last_sync_ms, __ATOMIC_RELAXED);
    if (cnt != synced || now - last >= BAN_FAST_SYNC_MS)
        ban_fast_reconcile_locked(now);
    pthread_mutex_unlock(&g_ban_lock);
}

/* 无锁 probe：返回命中槽下标（>=0），未命中返回 -1。
 * 不做时间调用、不取锁；s1==0 真空槽早停的正确性由「seq 永不回 0」保证。 */
static int ban_fast_probe(int family, const uint8_t addr[16], char ip_out[INET6_ADDRSTRLEN])
{
    uint32_t start = (uint32_t)(ban_fast_hash(family, addr) & BAN_FAST_MASK);
    for (uint32_t i = 0; i < BAN_FAST_SLOTS; ++i) {
        uint32_t idx = (start + i) & BAN_FAST_MASK;
        ban_fast_slot_t *s = &g_ban_fast[idx];
        uint32_t s1 = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);
        if (s1 == 0) break;
        if (s1 & 1u) continue;   /* 写中：跳过本槽，宁可本包漏判也不误判 */

        uint8_t fam = s->family;
        uint8_t a[16];
        char ips[INET6_ADDRSTRLEN];
        memcpy(a, s->addr, 16);
        memcpy(ips, s->ip_str, sizeof(ips));

        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        uint32_t s2 = __atomic_load_n(&s->seq, __ATOMIC_RELAXED);
        if (s1 != s2) continue;  /* 读期间被改写：丢弃本次快照 */

        if (fam != (uint8_t)BAN_FAST_TOMBSTONE && fam == (uint8_t)family &&
            memcmp(a, addr, 16) == 0) {
            if (ip_out) {
                memcpy(ip_out, ips, sizeof(ips));
                ip_out[INET6_ADDRSTRLEN - 1] = '\0';
            }
            return (int)idx;
        }
    }
    return -1;
}

/* 二进制地址封禁查询（reactor 热路径主入口）：
 * - 未命中 fast 快照 → 立即返回 0，全程零锁、零 clock_gettime、零字符串转换；
 * - 候选命中 → 持 g_ban_lock 查权威 g_ban_tab 复核 ban_until/ban_reason（精确无 stale 误封），
 *   并刷新 e->last_act（仅作满表 LRU 驱逐参考，原代码中不影响 ban_until 绝对过期时间）。 */
static int ban_is_banned_bin(int family, const uint8_t addr[16], int allow_reasons)
{
    int ban_n = __atomic_load_n(&g_ban_count, __ATOMIC_RELAXED);
    if (ban_n == 0)
        return 0;

    char slot_ip[INET6_ADDRSTRLEN];
    int slot_idx = ban_fast_probe(family, addr, slot_ip);
    if (slot_idx < 0) {
        static _Thread_local unsigned recon_tick = 0;
        unsigned t = ++recon_tick;
        if (ban_n != __atomic_load_n(&g_ban_fast_synced_count, __ATOMIC_RELAXED)) {
            if ((t & 0x3fu) == 0u)
                ban_fast_maybe_reconcile(1);
        } else if ((t & 0x3ffu) == 0u) {
            ban_fast_maybe_reconcile(0);
        }
        return 0;
    }

    uint64_t now = nsbc_now_ms();
    int hit = 0;
    pthread_mutex_lock(&g_ban_lock);
    if (ban_n != __atomic_load_n(&g_ban_fast_synced_count, __ATOMIC_RELAXED)) {
        /* 已持锁：顺手做一次全量对账并刷新候选槽号 */
        ban_fast_reconcile_locked(now);
        slot_idx = ban_fast_probe(family, addr, slot_ip);
    }

    ban_ent_t *e = ban_find_locked(slot_ip);
    if (e) {
        e->last_act = now;
        if (e->ban_until > now) {
            if (allow_reasons == 0)
                hit = 1;
            else if (e->ban_reason != 0 && (e->ban_reason & allow_reasons) != 0)
                hit = 1;
        }
    }

    if (slot_idx >= 0 && (!e || e->ban_until <= now)) {
        /* 权威表中已解封或已过期：将对应 fast 槽标墓碑自清（当前持写锁，槽内容未被其他写者改动） */
        ban_fast_slot_t *s = &g_ban_fast[slot_idx];
        uint8_t a[16];
        memcpy(a, s->addr, 16);
        if (s->family == (uint8_t)family && memcmp(a, addr, 16) == 0)
            ban_fast_tombstone_locked(s);
    }
    pthread_mutex_unlock(&g_ban_lock);
    return hit;
}

/* FNV-1a 32 位（项目惯例，与 cachedb 同款） */
unsigned ban_hash(const char *s)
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
                __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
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
        __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
    }
    return 1;
}

/* 递进封禁时长：第 n 次封禁 = base * 2^(n-1)，上限 max_s（0=不限；默认 7 天） */
uint32_t ban_duration_for_strikes(uint32_t base_s, int strikes, uint32_t max_s)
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
int ban_note_fail(const char *ip)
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
        __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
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
        ban_fast_put_ent_locked(e);
        banned_now = 1;
    }
    pthread_mutex_unlock(&g_ban_lock);
    return banned_now;
}

/* REGISTER ratelimit：纯频率，窗口内超阈值直接封（不管认证成败）。
 * 覆盖 MicroSIP 扫用户表场景——不停 REGISTER 触发 404/403 但没 authfail。
 * 阈值/窗口从 g_cfg 读（init / Web reload 均可调整）。 */
int ban_note_reg_req(const char *ip)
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
        __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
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
        ban_fast_put_ent_locked(e);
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
int ban_is_private_ip(const char *ip_str)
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
int ip_in_allowlist(const char *ip_str)
{
    if (!ip_str || !ip_str[0] || __atomic_load_n(&g_allow_cidr_n, __ATOMIC_RELAXED) == 0) return 0;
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
    int hit;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    hit = is_v4 ? bl_index_find_v4(&g_allow_index, ip_host[0])
                : bl_index_find_v6(&g_allow_index, ip_host);
    pthread_rwlock_unlock(&g_bl_rwlock);
    return hit;
}

/* ★ 把单个 IP / CIDR 追加进 GeoIP allowlist（trunk 对端永久放行）。
 *
 * 目的：已配置的 trunk/gateway 对端 IP 不该被 fail2ban 误封；一旦被封，
 * 它回给我们的 100/183/200/BYE 会在 reactor 层被 security_is_blocked 静默丢弃，
 * 表现为「我们发得出去、对端回了、我们却没处理」。
 *
 * @param cidr_or_ip 字面量 IP 或 CIDR（"1.2.3.4" / "1.2.3.0/24" / IPv6）；
 *                   hostname 无法在此处解析，返回 -2 由调用方忽略。
 * @param comment    备注（写入表供 OAM 展示），NULL 默认 "trunk"。
 * @return 0=已加入或已存在；-1=参数非法；-2=非字面量 IP/CIDR；-3=表满。
 * 线程安全：wrlock 下追加并重建索引；同一 CIDR 去重，reload 反复调用不会膨胀。 */
int security_allow_add(const char *cidr_or_ip, const char *comment)
{
    if (!cidr_or_ip || !cidr_or_ip[0]) return -1;
    int fam = 0, prefix = 0;
    uint32_t net[4] = {0};
    if (bl_parse_cidr(cidr_or_ip, &fam, net, &prefix) != 0)
        return -2;   /* hostname / 非法串：由调用方跳过 */

    pthread_rwlock_wrlock(&g_bl_rwlock);
    for (int i = 0; i < g_allow_cidr_n; ++i) {
        bl_cidr_t *e = &g_allow_cidr[i];
        if (e->enabled && e->family == fam && e->prefix == prefix &&
            memcmp(e->net, net, sizeof(net)) == 0) {
            pthread_rwlock_unlock(&g_bl_rwlock);
            return 0;   /* 已存在，去重 */
        }
    }
    if (g_allow_cidr_n >= BL_CIDR_MAX) {
        pthread_rwlock_unlock(&g_bl_rwlock);
        return -3;
    }
    bl_cidr_t *r = &g_allow_cidr[g_allow_cidr_n++];
    memset(r, 0, sizeof(*r));
    r->family  = fam;
    memcpy(r->net, net, sizeof(net));
    r->prefix  = prefix;
    r->enabled = 1;
    snprintf(r->value, sizeof(r->value), "%s", cidr_or_ip);
    snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : "trunk");
    bl_rebuild_indexes_locked();
    pthread_rwlock_unlock(&g_bl_rwlock);

    log_notice("security", "allow_add: %s (%s) → allowlist n=%d",
               cidr_or_ip, comment ? comment : "trunk", g_allow_cidr_n);
    return 0;
}

int ip_in_deny_cidr(const char *ip_str)
{
    if (!ip_str || !ip_str[0] || __atomic_load_n(&g_deny_cidr_n, __ATOMIC_RELAXED) == 0) return 0;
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
    int hit;
    pthread_rwlock_rdlock(&g_bl_rwlock);
    hit = is_v4 ? bl_index_find_v4(&g_deny_index, ip_host[0])
                : bl_index_find_v6(&g_deny_index, ip_host);
    pthread_rwlock_unlock(&g_bl_rwlock);
    return hit;
}

/* 主动 INVITE flood 检测：per-IP 窗口内新 INVITE 到达次数。
 * 阈值 ratelimit_invites_active（默认 20），共用 ratelimit_window_s（默认 60s）。
 * （被动 alloc-fail 计数 ban_note_inv_fail 已删除：alloc-fail 是全局容量信号，
 *  会连坐恰好经过的合法用户——2026-11-15 生产事故。）
 * 正常合法呼叫不会触发（坐席并发远低于 20 INVITE/s per IP）。
 * b2bua 在 txn_server_input 之前调本函数（纯 notify，返回值忽略）。 */
int ban_note_inv_count(const char *ip)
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
        __atomic_store_n(&g_ban_fast_synced_count, g_ban_count, __ATOMIC_RELAXED);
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
        ban_fast_put_ent_locked(e);
        banned_now = 1;
    }
    pthread_mutex_unlock(&g_ban_lock);
    return banned_now;
}

/* 成功清零：auth OK 后清除该 IP 的 fails/reqs/inv_req/inv_count 计数，
 * 并记录 last_ok —— 进入信任窗口，后续频率/失败计数不再触发封禁。
 * 正常用户偶尔输错密码不会被封死。 */
void ban_clear_counts(const char *ip)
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
void ban_note_success(const char *ip)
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
 *   传 BAN_REASON_AUTH_FAIL → reactor 层前置检查（parse 前只丢认证爆破）
 *   传 BAN_REASON_ALL（= 0x0F 所有位）→ INVITE 入口检查（全 block）
 *   传 0 → 兼容旧语义（所有 ban 原因都 block）
 *
 * 设计意图（CGNAT / 伪造源误伤隔离）：
 *   INVITE flood 与纯 REGISTER 频率 ban 不在 reactor socket 层全协议丢包，
 *   分别延后在 b2bua INVITE 入口 / sec_reg_cb REGISTER 分支精确拦截。 */
/* 内部版本：调用方已完成私网判定，跳过重复的 inet_pton（P1-1 热路径优化）。
 * ban_is_banned 仅在此之上加私网前置检查，语义完全一致。 */
static int ban_is_banned_nopriv(const char *ip, int allow_reasons)
{
    /* 表空时零成本返回：不取 clock、不碰全局锁。仅作提示，竞争下漏判一包可接受。 */
    if (__atomic_load_n(&g_ban_count, __ATOMIC_RELAXED) == 0)
        return 0;
    if (!ip || !ip[0]) return 0;

    /* P1-1：字符串接口（ban_is_banned）解析一次二进制 key 后走无锁 fast 快照，
     * 未命中直接返回，不再对未封禁 IP 争抢 g_ban_lock / 写 last_act。 */
    uint8_t addr[16];
    int fam = str_to_bin_ip(ip, addr);
    if (fam == AF_INET || fam == AF_INET6)
        return ban_is_banned_bin(fam, addr, allow_reasons);

    /* 非标准 IP 字面量 key 兜底：保留原锁内精确字符串查询（含原 ban_reason 分支语义） */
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
int ban_is_banned(const char *ip, int allow_reasons)
{
    if (ban_is_private_ip(ip)) return 0;
    return ban_is_banned_nopriv(ip, allow_reasons);
}

/* ★ 首次丢弃告警：同一 IP 只打一次 NOTICE，避免每包刷屏。
 * 仅在「确定要 drop」的分支调用（不是正常放行热路径），
 * 否则 security_is_blocked 的每 1024 次节流日志会掩盖首次误封，
 * 典型场景：配置好的 trunk 对端被 auto-ban 后其回包在 reactor 层被静默丢弃。 */
static void bl_log_first_drop(const char *ip, const char *why)
{
    static char s_seen[64][INET6_ADDRSTRLEN];
    static int  s_seen_n = 0;
    static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
    if (!ip || !ip[0]) return;
    pthread_mutex_lock(&lk);
    for (int i = 0; i < s_seen_n; ++i) {
        if (strcmp(s_seen[i], ip) == 0) { pthread_mutex_unlock(&lk); return; }
    }
    /* 表满：不再逐 IP 打（防大规模攻击刷屏），交给上层 1024 节流日志 */
    if (s_seen_n >= (int)(sizeof(s_seen) / sizeof(s_seen[0]))) {
        pthread_mutex_unlock(&lk);
        return;
    }
    snprintf(s_seen[s_seen_n++], INET6_ADDRSTRLEN, "%s", ip);
    pthread_mutex_unlock(&lk);
    log_notice("security",
               "security_is_blocked FIRST-DROP ip=%s via %s (further drops for this IP are silent)",
               ip, why);
}

/* reactor 层前置封禁/黑名单查询（recvfrom 后 parse 前调用）。
 * 只查 IP：ban_is_banned（动态 auto-ban 表）+ security_check_ip（静态 CIDR 黑名单）。
 * 不查 UA/号码前缀——它们需要 parse 后的 SIP 头，放在 b2bua 层更合适。
 * 返回 1=静默丢弃，0=放行。 */
int security_is_blocked(const nsbc_sa_t *src)
{
    if (!src) return 0;
    /* P1-1 快速路径：无 deny CIDR、静态黑名单未启用、封禁表为空时，
     * 直接放行，不做 inet_ntop/inet_pton、不取任何全局锁。
     * g_ban_count 用原子读作提示——即便与并发插入存在极窄竞争而漏判一包，
     * 下一包即恢复，符合"尽力而为"的封禁语义，但不影响已存在的封禁条目
     * （因为一旦非 0，就会走完整路径）。
     *
     * ★ 不把 g_allow_cidr_n 放进条件：allowlist 只用于"覆盖" deny/ban；
     * 在 deny 空、无 block 开关、ban 表空时，有 allow 项与否结论都是放行。
     * 若把 g_allow_cidr_n!=0 当慢路径条件，trunk 对端预置 allowlist 后
     * 每个 SIP 包都会走 inet_ntop + CIDR 索引 + ban hash，热路径白白变慢。 */

    /* 纯二进制解析（入口一次，热路径零 inet_ntop/inet_pton）：
     * v4-mapped IPv6 统一归一为 AF_INET；AF_UNSPEC（WS 桥等）原 sa_to_ip_str 得空串放行，保持一致。 */
    uint8_t addr[16];
    int family = sa_to_bin_ip(src, addr);
    if (family == 0)
        return 0;

    int deny_n  = __atomic_load_n(&g_deny_cidr_n, __ATOMIC_RELAXED);
    int allow_n = __atomic_load_n(&g_allow_cidr_n, __ATOMIC_RELAXED);
    int ban_n   = __atomic_load_n(&g_ban_count, __ATOMIC_RELAXED);
    /* security_check_ip 仅查 g_cfg.blacklist_cidrs，且受 block_on_* 开关门控；
     * 静态黑名单列表为空时该检查必返回 0（精确原子判空，无需额外维护跨 TU 计数器）。 */
    int bl_on   = (g_cfg.block_on_register || g_cfg.block_on_invite) &&
                  (__atomic_load_n(&g_cfg.blacklist_cidrs[0], __ATOMIC_RELAXED) != '\0');

    /* P1-1 修订：block_on_* 只是命中后的处置开关，不再作为跳过字符串慢路径的前置条件。
     * deny CIDR 空 + ban 表空 + 静态黑名单为空（或未启用）→ 结论必为放行（allowlist 命中也只是放行）。 */
    if (deny_n == 0 && ban_n == 0 && !bl_on)
        return 0;

    /* Key must be the PURE IP (no port): nsbc_sa_fmt() appends ":port",
     * which never matches the ban table (keyed by pure IP from
     * registrar/guard paths) nor parses as an address for CIDR matching.
     * sa_to_ip_str() is the same formatter the ban producers use. */

    /* === Layer 0: GeoIP deny CIDR（最高优先级，先于一切）===
     * 命中 → 直接 silent drop，不进入后续任何逻辑 */
    if (deny_n > 0 && bin_in_cidr_index(&g_deny_index, family, addr)) {
        static __thread unsigned dcnt = 0;
        char ip[INET6_ADDRSTRLEN];
        bin_to_ip_str(family, addr, ip);
        if (dcnt++ % 1024 == 0)
            log_debug("security",
                      "security_is_blocked ip=%s via deny CIDR (GeoIP)", ip);
        bl_log_first_drop(ip, "deny CIDR (GeoIP)");
        return 1;
    }

    /* === Layer 0: GeoIP allowlist（可信来源跳过整个 auto-ban 路径）===
     * 命中 → 放行 + 跳过 ban_is_banned（allowlist 里的 IP 不应该被动态封禁）
     * 这是用户诉求的核心修复：GeoIP allowlist 在 auto-ban 之前检查 */
    if (allow_n > 0 && bin_in_cidr_index(&g_allow_index, family, addr)) return 0;

    /* 0. 私网跳过 —— auto-ban producer 端已经 skip，这里再加一层入口 skip
     *    双保险：动态 ban 表 + 静态 CIDR 黑名单都不应该封私网段
     *    （管理员不太可能把整个 10.0.0.0/8 配成黑名单，那会封掉内网所有设备）。 */
    if (family == AF_INET) {
        if (is_private_v4_fast(bin_ip4_hbo(addr))) return 0;
    } else {
        if (is_private_v6_fast(addr)) return 0;
    }

    /* 1. 动态封禁表（auto-ban）—— CGNAT / NAT 误伤关键隔离：
     *    reactor parse 前 socket 层只丢 AUTH_FAIL（认证爆破）与 MANUAL（运维显式封禁）。
     *    BAN_REASON_REG_REQ（REGISTER 频率）UDP 源地址可伪造：若在此全协议丢包，
     *    伪造 20 个 REG 即可让受害者 NAT 的 200 OK/BYE/INVITE 全被丢 1 小时。
     *    REG_REQ 频率封禁仍在 sec_reg_cb 的 REGISTER 分支精确拦截（不受影响）。
     *    查询改走无锁 seqlock 快照（候选命中再锁内按 reason 掩码权威复核）。 */
    if (ban_n > 0 &&
        ban_is_banned_bin(family, addr, BAN_REASON_AUTH_FAIL | BAN_REASON_INV_REQ | BAN_REASON_MANUAL)) {
        static __thread unsigned dbg = 0;
        char ip[INET6_ADDRSTRLEN];
        bin_to_ip_str(family, addr, ip);
        if (dbg++ % 1024 == 0)
            log_debug("security",
                      "security_is_blocked ip=%s via ban_is_banned (auth_fail|inv_req|manual)",
                      ip);
        bl_log_first_drop(ip, "ban_is_banned (auto-ban)");
        return 1;
    }

    /* 2. 静态 CIDR 黑名单（仅 block_on_register/invite 启用时） */
    if (bl_on) {
        char ip[INET6_ADDRSTRLEN];
        bin_to_ip_str(family, addr, ip);
        if (security_check_ip(ip, &g_cfg)) {
            static __thread unsigned dbg2 = 0;
            if (dbg2++ % 1024 == 0)
                log_debug("security",
                          "security_is_blocked ip=%s via security_check_ip CIDR (block_on_reg=%d block_on_inv=%d)",
                          ip, g_cfg.block_on_register, g_cfg.block_on_invite);
            bl_log_first_drop(ip, "security_check_ip CIDR");
            return 1;
        }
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

#define GEOIP_MAX_FILE_BYTES (64u * 1024u * 1024u)   /* 64MB 上限，远超正常 GeoIP CIDR 列表 */
    /* open(O_NONBLOCK) + fstat 防 TOCTOU 与 FIFO 打开阻塞，拒绝字符设备(/dev/zero)等非普通文件 */
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (out_err) snprintf(out_err, err_sz, "open(%s): %s", path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0) {
        if (out_err) snprintf(out_err, err_sz, "fstat(%s): %s", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (!S_ISREG(st.st_mode)) {
        if (out_err) snprintf(out_err, err_sz, "not a regular file: %s", path);
        close(fd);
        return -1;
    }
    if (st.st_size < 0 || (uint64_t)st.st_size > (uint64_t)GEOIP_MAX_FILE_BYTES) {
        if (out_err) snprintf(out_err, err_sz, "file too large (%lld bytes, max %u): %s",
                              (long long)st.st_size, (unsigned)GEOIP_MAX_FILE_BYTES, path);
        close(fd);
        return -1;
    }
    FILE *f = fdopen(fd, "r");
    if (!f) {
        if (out_err) snprintf(out_err, err_sz, "fdopen(%s): %s", path, strerror(errno));
        close(fd);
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
    size_t bytes_read = 0;
    size_t max_lines = (size_t)BL_CIDR_MAX * 32u;   /* 防海量空行/注释行拖长管理线程 */
    size_t line_no = 0;
    char line[256];
    while (line_no < max_lines && bytes_read < GEOIP_MAX_FILE_BYTES &&
           fgets(line, sizeof(line), f)) {
        ++line_no;
        size_t got = strnlen(line, sizeof(line));
        bytes_read += got;
        int complete = (got > 0 && line[got - 1] == '\n') || feof(f);
        if (!complete) {
            /* 超长行：丢弃至行尾并计入字节预算，避免截断片段被当成合法 CIDR */
            int ch;
            while ((ch = fgetc(f)) != EOF) {
                if (++bytes_read >= GEOIP_MAX_FILE_BYTES) break;
                if (ch == '\n') break;
            }
            skipped++;
            continue;
        }
        /* strip leading/trailing whitespace */
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        size_t plen = strnlen(p, sizeof(line) - (size_t)(p - line));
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
        memset(r, 0, sizeof(*r));
        r->family = fam;
        memcpy(r->net, net, sizeof(net));
        r->prefix = prefix;
        r->enabled = 1;
        snprintf(r->value, sizeof(r->value), "%s", p);
        snprintf(r->comment, sizeof(r->comment), "geoip");
        count++;
    }
    int read_err = ferror(f);
    fclose(f);
    if (read_err) {
        free(tmp);
        if (out_err) snprintf(out_err, err_sz, "read error on %s", path);
        return -1;
    }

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

void ban_clear_all(void)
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
    /* 同步失效 fast 快照（标记墓碑并清零 synced_count），锁内完成 */
    ban_fast_reconcile_locked(nsbc_now_ms());
    pthread_mutex_unlock(&g_ban_lock);
}
