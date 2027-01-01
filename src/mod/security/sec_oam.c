/*
 * NSBC Security — OAM 运维命令处理器与 CCMD 注册（从 security.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "sec_internal.h"
#include "app_ctx.h"
#include "cfg.h"
#include "log.h"
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>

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
#define ban_entry_sync_fast_locked sec__ban_entry_sync_fast_locked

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
    if (argc < 1 || !argv[0] || !argv[0][0]) {
        c->io_printf(c->io_ud, "ERR usage: security.ban.add <ip> [duration_s]\n");
        return NSBC_ERR;
    }
    /* 统一拆参：支持粘合格式 "security.ban.add 1.2.3.4 60"（含带时长单 token 提取）
     * 与分参数 argv[0]=cmd, argv[1]=ip, argv[2]=dur 两种布局 */
    const char *cmd = "security.ban.add";
    size_t cmdlen = strlen(cmd);
    const char *p0 = argv[0];
    if (strncmp(p0, cmd, cmdlen) == 0 &&
        (p0[cmdlen] == '\0' || p0[cmdlen] == ' ' || p0[cmdlen] == '\t'))
        p0 += cmdlen;

    char argbuf[512];
    int n0 = snprintf(argbuf, sizeof(argbuf), "%s", p0);
    if (n0 < 0 || (size_t)n0 >= sizeof(argbuf)) {
        c->io_printf(c->io_ud, "ERR args too long\n");
        return NSBC_ERR;
    }
    size_t used = (size_t)n0;
    char *tmpw = argbuf;
    while (*tmpw == ' ' || *tmpw == '\t' || *tmpw == '\r' || *tmpw == '\n') tmpw++;
    if (!*tmpw) {
        used = 0;
        argbuf[0] = '\0';
        for (int i = 1; i < argc && i <= 2; ++i) {
            if (!argv[i]) continue;
            int m = snprintf(argbuf + used, sizeof(argbuf) - used, "%s%s",
                             used ? " " : "", argv[i]);
            if (m < 0 || (size_t)m >= sizeof(argbuf) - used) {
                c->io_printf(c->io_ud, "ERR args too long\n");
                return NSBC_ERR;
            }
            used += (size_t)m;
        }
    }

    char *save = NULL;
    char *ip_tok = strtok_r(argbuf, " \t\r\n", &save);
    char *dur_tok = strtok_r(NULL, " \t\r\n", &save);
    const char *dur_arg = dur_tok ? dur_tok : (argc >= 3 && argv[2] ? argv[2] : NULL);
    if (!ip_tok) {
        c->io_printf(c->io_ud, "ERR ip empty\n");
        return NSBC_ERR;
    }

    /* 严格 IP 字面量校验并规范化（::ffff:v4 归一成 IPv4，与 ban_is_banned 查找键一致） */
    char ip_norm[INET6_ADDRSTRLEN];
    struct in_addr a4;
    struct in6_addr a6;
    if (inet_pton(AF_INET, ip_tok, &a4) == 1) {
        if (!inet_ntop(AF_INET, &a4, ip_norm, sizeof(ip_norm))) return NSBC_ERR;
    } else if (inet_pton(AF_INET6, ip_tok, &a6) == 1) {
        static const unsigned char v4map[12] = {0,0,0,0,0,0,0,0,0,0,0xff,0xff};
        if (memcmp(a6.s6_addr, v4map, 12) == 0) {
            if (!inet_ntop(AF_INET, &a6.s6_addr[12], ip_norm, sizeof(ip_norm))) return NSBC_ERR;
        } else {
            if (!inet_ntop(AF_INET6, &a6, ip_norm, sizeof(ip_norm))) return NSBC_ERR;
        }
    } else {
        c->io_printf(c->io_ud, "ERR invalid ip literal: %s\n", ip_tok);
        return NSBC_ERR;
    }
    /* duration_s：可选，严格正整数（拒绝 "60abc"/负数/溢出）；缺省用 g_cfg.ban_duration_s，max 封顶 */
    long duration_s = g_cfg.ban_duration_s > 0 ? g_cfg.ban_duration_s : 3600;
    if (dur_arg) {
        errno = 0;
        char *endp = NULL;
        long d = strtol(dur_arg, &endp, 10);
        if (errno != 0 || endp == dur_arg || !endp || *endp != '\0' || d <= 0 || d > INT_MAX) {
            c->io_printf(c->io_ud, "ERR invalid duration_s: %s\n", dur_arg);
            return NSBC_ERR;
        }
        duration_s = d;
    }
    if (duration_s > g_cfg.ban_duration_max_s && g_cfg.ban_duration_max_s > 0)
        duration_s = g_cfg.ban_duration_max_s;

    pthread_mutex_lock(&g_ban_lock);
    unsigned bucket = ban_hash(ip_norm);
    ban_ent_t *e = NULL;
    for (ban_ent_t *cur = g_ban_tab[bucket]; cur; cur = cur->next) {
        if (strcmp(cur->ip, ip_norm) == 0) { e = cur; break; }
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
            /* 满表驱逐过期项 —— 使用独立桶指针 sp，避免破坏目标桶索引 */
            int freed = 0;
            for (int b = 0; b < BAN_HASH_BUCKETS; ++b) {
                ban_ent_t **sp = &g_ban_tab[b];
                while (*sp) {
                    ban_ent_t *x = *sp;
                    if (x->ban_until <= now) {
                        *sp = x->next;
                        free(x);
                        --g_ban_count;
                        ++freed;
                    } else {
                        sp = &x->next;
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
        snprintf(e->ip, sizeof(e->ip), "%s", ip_norm);
        e->win_start = now;
        e->fails = g_cfg.authfail_threshold + 1; /* 人为超过 threshold：确保 ban_clear_counts 不会提前解除 */
        e->next = g_ban_tab[bucket];
        g_ban_tab[bucket] = e;
        ++g_ban_count;
    }

    /* 设 ban_until：取 max(现状, now+duration)，不削短已有的 auto-ban 时间 */
    uint64_t target = now + (uint64_t)duration_s * 1000;
    if (target > e->ban_until)
        e->ban_until = target;
    e->ban_reason |= BAN_REASON_MANUAL;
    e->last_act = now;
    ban_entry_sync_fast_locked(e);   /* 立即同步无锁快表，热路径判定马上生效 */
    uint64_t final_until = e->ban_until;
    int final_reason = e->ban_reason;
    pthread_mutex_unlock(&g_ban_lock);

    log_info("security", "ban.add ip=%s duration_s=%ld until_s=%llu reason=MANUAL(0x%x)",
             ip_norm, duration_s,
             (unsigned long long)(final_until / 1000), final_reason);
    c->io_printf(c->io_ud,
                 "OK security.ban.add ip=%s duration_s=%ld until_s=%llu reason=MANUAL\n",
                 ip_norm, duration_s, (unsigned long long)(final_until / 1000));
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

void sec__register_oam_cmds(cmd_reg_t *creg, struct nsbc_ctx *ctx)
{
    if (!creg) {
        log_warn("security", "cmd registry null — ban mgmt cmds unavailable");
        return;
    }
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
}

void sec__unregister_oam_cmds(cmd_reg_t *creg)
{
    if (!creg) return;
    static const char *const names[] = {
        "security.ban.list",
        "security.ban.add",
        "security.ban.unban",
        "security.ban.clear",
        "security.blacklist.list",
        "security.blacklist.reload",
        "security.cfg.reload",
        "security.geoip.load_deny",
        "security.geoip.load_allow",
        "security.geoip.reload",
        "security.geoip.list",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
        cmd_unregister(creg, names[i]);
}
