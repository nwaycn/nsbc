/* 配置热加载命令组（REQ-DATA-SVC-003 P0，骨架）
 *
 * 命令注册到 cmd_registry（obs_control.c 的 cmd_reg）：
 *   extensions.reload <json>      CMD_L2_ADMIN
 *   gateways.reload <json>        CMD_L2_ADMIN
 *   trunks.reload <json>          CMD_L2_ADMIN
 *   dialplan-rules.reload <json>  CMD_L2_ADMIN
 *   profiles.reload <json>        CMD_L2_ADMIN  ← sip_profile.c 已有骨架实现
 *   profiles.list                 CMD_L1_MONITOR
 *
 * 每个 reload handler 做三件事：
 *   [1] cJSON_Parse(argv[1]) 解析 JSON 数组
 *   [2] 调对应模块的 _reload_json()（如 ext_table_reload_json）
 *   [3] log_audit("oam", "control-config-reload", "module=... n=...")
 *
 * 失败：cmd_printf 回 ERR + out_err；log_audit 记结果
 * 成功：cmd_printf 回 OK loaded=N
 *
 * cJSON 依赖：假期回来在 CMakeLists.txt 加 cJSON 子模块或 pkg-config
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "cmd_registry.h"
#include "oam_internal.h"
#include "log.h"
#include "sip_profile.h"
#include "sip_transport.h"
#include "app_ctx.h"       /* nsbc_get_ctx() — 拿 ctx->sip_tr / ctx->rt */
#include "nsbc_common.h"
#include "ivr.h"
#include "route_table.h"   /* rt_trunk_count / rt_trunk_at — trunks.list */
#include "dialplan.h"      /* dp_oam_get_active — dialplan.show */
#include "queue.h"         /* cq_ext_pause/resume/get/list_json — 座席置忙 */
#include "rating.h"        /* rate_upsert / rate_clear_plan / account_reload_json */
#include <cjson/cJSON.h>   /* 计费 reload：解析 Web 推送的费率与账户数组 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- 模块 reload 函数签名（假期回来各模块实现） ----
 * 每个函数：cJSON 解析 → 替换内存表；失败返回 NSBC_ERR + out_err
 * 与 sip_profile.c 的 sip_profiles_reload_json() 完全同模式 */
extern int ext_table_reload_json(const char *json, char *out_err, size_t err_sz);
extern int gw_table_reload_json(const char *json, char *out_err, size_t err_sz);
extern int trunk_table_reload_json(const char *json, char *out_err, size_t err_sz);
extern int dp_rules_reload_json(const char *json, char *out_err, size_t err_sz);
extern int queue_table_reload_json(const char *json, char *out_err, size_t err_sz);
extern int conf_rooms_reload_json(const char *json, char *out_err, size_t err_sz);

/* ---- 通用 reload handler（5 个命令共享） ---- */

#define RELOAD_JSON_MAX (32 * 1024 * 1024)  /* 32MB — 支持 90000+ extensions 全量 reload */

static int cmd_reload_generic(
    cmd_ctx_t *c,
    int argc, char **argv,
    void *ud)
{
    const char *module = (const char *)ud;  /* reload name（审计用） */
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2) {
        c->io_printf(c->io_ud, "ERR usage: %s.reload <json>\n", module);
        return NSBC_INVAL;
    }

    /* ★ 2026-11-13 修复：tokenize_cmd 按空格切分，JSON 字段值里的空格
     * （如 "Internal extension-to-extension"）会把 JSON 拆成多个 argv！
     * 拼回所有 argv[1..argc-1] 为完整 JSON，再传给 _reload_json()。
     * 堆分配：RELOAD_JSON_MAX=32MB 太大，不能放栈上。 */
    size_t maxj = (size_t)RELOAD_JSON_MAX + 1;
    char *json_buf = (char *)malloc(maxj);
    if (!json_buf) {
        c->io_printf(c->io_ud, "ERR OOM json_buf\n");
        return NSBC_NOMEM;
    }
    json_buf[0] = '\0';
    size_t pos = 0;
    for (int i = 1; i < argc && pos < (size_t)RELOAD_JSON_MAX; ++i) {
        if (i > 1) json_buf[pos++] = ' ';  /* tokenize_cmd 吃掉了空格，补回来 */
        size_t l = strlen(argv[i]);
        if (pos + l > (size_t)RELOAD_JSON_MAX) { l = (size_t)RELOAD_JSON_MAX - pos; }
        memcpy(json_buf + pos, argv[i], l);
        pos += l;
    }
    json_buf[pos] = '\0';

    if (pos == 0 || pos > (size_t)RELOAD_JSON_MAX) {
        free(json_buf);
        c->io_printf(c->io_ud, "ERR json invalid or too large (max %d)\n", RELOAD_JSON_MAX);
        return NSBC_INVAL;
    }

    /* 假期回来：调对应模块的 _reload_json()
     *   int rc = ext_table_reload_json(json_buf, err, sizeof(err)); */
    char err[256] = {0};
    int rc;
    obs_control_admin_lock();
    if (strcmp(module, "extensions") == 0)       rc = ext_table_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "gateways") == 0)    rc = gw_table_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "trunks") == 0)     rc = trunk_table_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "dialplan-rules") == 0) rc = dp_rules_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "profiles") == 0)   rc = sip_profiles_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "queues") == 0)    rc = queue_table_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "ivr") == 0)        rc = ivr_menus_reload_json(json_buf, err, sizeof(err));
    else if (strcmp(module, "conference") == 0) rc = conf_rooms_reload_json(json_buf, err, sizeof(err));
    else { rc = NSBC_INVAL; snprintf(err, sizeof(err), "unknown module %s", module); }

    if (rc == NSBC_OK && strcmp(module, "profiles") == 0) {
        nsbc_ctx_t *ctx = nsbc_get_ctx();
        if (ctx && ctx->sip_tr) {
            int src = sip_tr_sync_from_profiles((sip_transport_t *)ctx->sip_tr);
            llog(LOG_INFO, "oam", "profiles.reload → sip_tr_sync_from_profiles rc=%d", src);
            if (src != NSBC_OK) {
                rc = src;
                snprintf(err, sizeof(err), "listener sync failed rc=%d", src);
            }
        } else {
            llog(LOG_WARN, "oam", "profiles.reload: sip_tr not ready, skip listener sync");
        }
    }
    obs_control_admin_unlock();

    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK %s.reload success\n", module);
        log_audit("oam", "control-config-reload", "module=%s result=ok", module);
    } else {
        c->io_printf(c->io_ud, "ERR %s.reload failed: %s\n", module, err[0] ? err : "unknown");
        log_audit("oam", "control-config-reload",
                  "module=%s result=err rc=%d", module, rc);
    }
    free(json_buf);
    return rc;
}

/* ---- 5 个命令注册 ---- */

static int cmd_extensions_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"extensions"); }
static int cmd_gateways_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"gateways"); }
static int cmd_trunks_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"trunks"); }
static int cmd_dialplan_rules_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"dialplan-rules"); }
static int cmd_profiles_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"profiles"); }
static int cmd_queues_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"queues"); }
static int cmd_ivr_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"ivr"); }
static int cmd_conference_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
    { (void)ud; return cmd_reload_generic(c, argc, argv, (void *)"conference"); }

static int cmd_profiles_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (sip_profile_count() == 0) {
        c->io_printf(c->io_ud, "profiles=0\n");
        return NSBC_OK;
    }
    c->io_printf(c->io_ud,
                 "%-16s %-8s %-16s %-8s %-8s %-8s %-10s\n",
                 "NAME", "ENABLED", "SIP_IP", "UDP", "TCP", "TLS", "STATE");
    for (unsigned i = 0; i < sip_profile_count(); ++i) {
        sip_profile_t *p = sip_profile_at(i);
        if (!p) continue;
        c->io_printf(c->io_ud,
                     "%-16s %-8d %-16s %-8s %-8s %-8s %-10s\n",
                     p->name, p->enabled, p->sip_ip,
                     p->enable_udp  ? (p->sip_udp_port  > 0 ? (const char *)"on"  : (const char *)"0")  : (const char *)"off",
                     p->enable_tcp  ? (p->sip_tcp_port  > 0 ? (const char *)"on"  : (const char *)"0")  : (const char *)"off",
                     p->enable_tls  ? (p->sip_tls_port  > 0 ? (const char *)"on"  : (const char *)"0")  : (const char *)"off",
                     (p->state == SIP_PROFILE_OK ? "OK" :
                      p->state == SIP_PROFILE_ERROR ? "ERROR" :
                      p->state == SIP_PROFILE_DISABLED ? "DISABLED" : "RELOADING"));
    }
    c->io_printf(c->io_ud, "-- %u profiles\n", sip_profile_count());
    return NSBC_OK;
}

/* ---- trunks.list：遍历 route_table，输出所有已加载 trunk ----
 * 列：NAME / KIND / HOST:PORT / ENABLED / OPEN / IN_USE / PROFILE
 * route_table 由 reload 原子替换：入口一次 ACQUIRE 读入局部 rt 复用（消除判空与
 * 传参两次裸读撕裂），旧表由换表方 60s 退休链保护宽限期内遍历安全。 */
static int cmd_trunks_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;

    nsbc_ctx_t *ctx = nsbc_get_ctx();
    route_table_t *rt = ctx ? __atomic_load_n(&ctx->rt, __ATOMIC_ACQUIRE) : NULL;
    if (!rt) {
        c->io_printf(c->io_ud, "trunks=0 (no route_table)\n");
        return NSBC_OK;
    }

    int n = rt_trunk_count(rt);
    if (n == 0) {
        c->io_printf(c->io_ud, "trunks=0\n");
        return NSBC_OK;
    }

    c->io_printf(c->io_ud,
                 "%-24s %-12s %-32s %-8s %-6s %-8s %-16s\n",
                 "NAME", "KIND", "HOST:PORT", "ENABLED", "OPEN", "IN_USE", "PROFILE");
    for (int i = 0; i < n; ++i) {
        const trunk_t *tr = rt_trunk_at(rt, i);
        if (!tr) continue;
        const char *kind = (tr->kind == TRUNK_STATIC_PEER) ? "static" :
                           (tr->kind == TRUNK_REGISTER)    ? "register" :
                           (tr->kind == TRUNK_AUTH_OUT)    ? "auth_out" : "?";
        c->io_printf(c->io_ud,
                     "%-24s %-12s %-16s:%-5u %-8d %-6s %-8lu %-16s\n",
                     tr->name, kind, tr->host, tr->port,
                     tr->enabled,
                     rt_trunk_is_open(rt, i) ? "open" : "CLOSED",
                     (unsigned long)rt_trunk_in_use(rt, i),
                     tr->profile_name[0] ? tr->profile_name : "-");
    }
    c->io_printf(c->io_ud, "-- %d trunks\n", n);

    /* 同时列出 trunk groups（如有） */
    int ng = rt_group_count(rt);
    if (ng > 0) {
        c->io_printf(c->io_ud, "\n%-24s %-8s %s\n", "GROUP", "MEMBERS", "STICKY");
        for (int i = 0; i < ng; ++i) {
            const trunk_group_t *g = rt_group_at(rt, i);
            if (!g) continue;
            c->io_printf(c->io_ud, "%-24s %-8d %s\n",
                         g->name, g->nmembers,
                         g->sticky_by_caller ? "sticky" : "hash");
        }
        c->io_printf(c->io_ud, "-- %d groups\n", ng);
    }
    return NSBC_OK;
}

/* ---- dialplan.show：遍历 dp_ctx.active，输出所有已加载规则 ----
 * 列：ID / PRIO / PROFILE / MATCH / LAYER / TARGET / STRIP / ADD_PREFIX / ENABLED
 * active 表 RCU 原子读，所有权属 signaling —— 只读不 free。 */
static int cmd_dialplan_show(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)argc; (void)argv; (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;

    dp_table_t *tbl = dp_oam_get_active();
    if (!tbl || tbl->count == 0) {
        c->io_printf(c->io_ud, "dialplan_rules=0 (no active table)\n");
        return NSBC_OK;
    }

    c->io_printf(c->io_ud,
                 "%-6s %-6s %-12s %-20s %-6s %-24s %-6s %-12s %-8s\n",
                 "ID", "PRIO", "PROFILE", "MATCH", "LAYER", "TARGET", "STRIP", "ADD_PREFIX", "PERM");
    for (size_t i = 0; i < tbl->count; ++i) {
        const dp_rule_t *r = &tbl->rules[i];
        const char *layer = (r->layer == DP_LAYER_EXT) ? "EXT" :
                            (r->layer == DP_LAYER_OUT) ? "OUT" :
                            (r->layer == DP_LAYER_BIZ) ? "BIZ" : "?";
        /* match pattern：按 pm_type_t 类型加前缀（PREFIX/EXACT/RANGE/DIGIT/REGEX） */
        char match_str[32];
        const char *type_tag =
            (r->match.type == PM_REGEX) ? "re" :
            (r->match.type == PM_PREFIX) ? "pre" :
            (r->match.type == PM_EXACT) ? "eq" :
            (r->match.type == PM_RANGE) ? "rng" :
            (r->match.type == PM_DIGIT) ? "dig" : "?";
        snprintf(match_str, sizeof(match_str), "%s:%s",
                 type_tag, r->match.pattern[0] ? r->match.pattern : "");
        c->io_printf(c->io_ud,
                     "%-6u %-6d %-12s %-20s %-6s %-24s %-6d %-12s %-8u\n",
                     r->id, r->prio,
                     r->profile_name[0] ? r->profile_name : "-",
                     match_str, layer,
                     r->target[0] ? r->target : "-",
                     r->strip,
                     r->add_prefix[0] ? r->add_prefix : "-",
                     r->perm);
    }
    c->io_printf(c->io_ud, "-- %zu rules (active)\n", tbl->count);
    return NSBC_OK;
}

/* ============================================================
 * 计费热加载：rate.reload / rate_plan_entries.reload / accounts.reload
 * ------------------------------------------------------------
 * 这三条命令原先注册成 cmd_reload_noop（"Web DB authoritative"），Web 推下来的
 * 费率与账户被整包丢弃 ⇒ C 侧 bill_rate_count=0 / bill_account_count=0，
 * 所有呼叫 pre-auth 一律 NOENT，严格口径下被静默拆线（计费完全不生效）。
 * 这里改成真正写进 billing_t：费率全量替换 + 账户全量 upsert。
 * ============================================================ */

static const char *rl_jstr(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    return (v && cJSON_IsString(v) && v->valuestring) ? v->valuestring : NULL;
}

static int64_t rl_ji64(cJSON *o, const char *k)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, k);
    if (v == NULL) return 0;
    if (cJSON_IsNumber(v)) return (int64_t)v->valuedouble;
    if (cJSON_IsString(v) && v->valuestring) return strtoll(v->valuestring, NULL, 10);
    return 0;
}

/* tokenize_cmd 按空格切分，JSON 里的空格（名称带空格）会被拆到多个 argv，
 * 这里把 argv[1..] 用空格拼回完整 JSON。返回 malloc 的内存，调用方 free。 */
static char *rl_join_json(int argc, char **argv)
{
    size_t maxj = (size_t)RELOAD_JSON_MAX + 1;
    char *buf = (char *)malloc(maxj);
    size_t pos = 0;
    if (buf == NULL) return NULL;
    for (int i = 1; i < argc && pos < (size_t)RELOAD_JSON_MAX; ++i) {
        if (i > 1) buf[pos++] = ' ';
        size_t l = strlen(argv[i]);
        if (pos + l > (size_t)RELOAD_JSON_MAX) l = (size_t)RELOAD_JSON_MAX - pos;
        memcpy(buf + pos, argv[i], l);
        pos += l;
    }
    buf[pos] = '\0';
    if (pos == 0) { free(buf); return NULL; }
    return buf;
}

static billing_t *rl_billing(void)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    return (ctx && ctx->billing) ? (billing_t *)ctx->billing : NULL;
}

/* 费率条目字段映射（rate_tables 与 rate_plan_entries 共用） */
static void rl_fill_rate(cJSON *o, rate_entry_t *r, int is_plan_entry)
{
    const char *s;
    memset(r, 0, sizeof(*r));
    r->enabled = 1;
    r->bill_inc_s = 60;

    if ((s = rl_jstr(o, "prefix")) != NULL)
        snprintf(r->prefix, sizeof(r->prefix), "%s", s);
    if ((s = rl_jstr(o, "name")) != NULL)
        snprintf(r->name, sizeof(r->name), "%s", s);

    r->unit_price_uc    = rl_ji64(o, "unit_price_uc");
    r->price_per_min_uc = rl_ji64(o, "price_per_min_uc");
    r->connect_fee_uc   = rl_ji64(o, "connect_fee_uc");

    int64_t inc = rl_ji64(o, "bill_inc_s");
    r->bill_inc_s = (inc > 0) ? (int)inc : 60;
    r->min_bill_s = (int)rl_ji64(o, "min_bill_s");
    r->initial_s  = (int)rl_ji64(o, "initial_s");

    cJSON *e = cJSON_GetObjectItemCaseSensitive(o, "enabled");
    if (e != NULL) {
        if (cJSON_IsBool(e))       r->enabled = cJSON_IsTrue(e) ? 1 : 0;
        else if (cJSON_IsNumber(e)) r->enabled = (e->valuedouble != 0) ? 1 : 0;
        else if (cJSON_IsString(e)) r->enabled = (e->valuestring && strcmp(e->valuestring, "0") != 0) ? 1 : 0;
    }

    r->tier_min_sec = rl_ji64(o, "tier_min_sec");
    r->tier_max_sec = rl_ji64(o, "tier_max_sec");
    r->trunk_id     = rl_ji64(o, "trunk_id");
    r->precedence   = (int)rl_ji64(o, "precedence");
    /* 适用方向：0=双向通用 / 1=仅呼出 / 2=仅呼入 */
    r->direction    = (int)rl_ji64(o, "direction");

    /* rate_plan_entries 的主键字段叫 plan_id；rate_tables 叫 rate_plan_id */
    if (is_plan_entry) {
        r->rate_plan_id = rl_ji64(o, "plan_id");
        if (r->rate_plan_id == 0) r->rate_plan_id = rl_ji64(o, "rate_plan_id");
    } else {
        r->rate_plan_id = rl_ji64(o, "rate_plan_id");
    }

    if ((s = rl_jstr(o, "time_from")) != NULL)
        snprintf(r->time_from, sizeof(r->time_from), "%s", s);
    if ((s = rl_jstr(o, "time_to")) != NULL)
        snprintf(r->time_to, sizeof(r->time_to), "%s", s);
    if ((s = rl_jstr(o, "weekdays")) != NULL)
        snprintf(r->weekdays, sizeof(r->weekdays), "%s", s);
}

/* 遍历回调上下文（只读收集，绝不回调 billing 写接口以免 rdlock 重入死锁） */
typedef struct {
    int plan_entries;             /* 1=目标为费率组(rate_plan_id!=0)，0=全局(rate_plan_id==0) */
    const rate_entry_t *list;     /* 新快照条目 */
    int n_list;
    int keep_n;                   /* 不属于目标组、需保留的条目数 */
    struct { char prefix[RATE_PREFIX_MAX]; int64_t plan_id; } *del_keys;
    int n_del;
    int collect_del;              /* 0=只统计 keep_n，1=收集待删旧 key */
} rl_rate_scan_t;

static int rl_rate_in_new_list(const rl_rate_scan_t *sc, const rate_entry_t *r)
{
    for (int i = 0; i < sc->n_list; ++i) {
        if (strcmp(sc->list[i].prefix, r->prefix) == 0 &&
            sc->list[i].rate_plan_id == r->rate_plan_id &&
            sc->list[i].direction == r->direction)
            return 1;
    }
    return 0;
}

static int rl_rate_scan_cb(const rate_entry_t *r, void *ud)
{
    rl_rate_scan_t *sc = (rl_rate_scan_t *)ud;
    int in_target = sc->plan_entries ? (r->rate_plan_id != 0) : (r->rate_plan_id == 0);
    if (!in_target) {
        if (!sc->collect_del) sc->keep_n++;
        return NSBC_OK;
    }
    if (!sc->collect_del || rl_rate_in_new_list(sc, r))
        return NSBC_OK;
    /* 该旧条目三元组不在新快照中：其 (prefix, plan_id) 需清理（之后统一回补新条目）。
     * 按 (prefix, plan_id) 去重，避免 rate_delete 不区分 direction 误删后遗漏。 */
    for (int i = 0; i < sc->n_del; ++i) {
        if (sc->del_keys[i].plan_id == r->rate_plan_id &&
            strcmp(sc->del_keys[i].prefix, r->prefix) == 0)
            return NSBC_OK;
    }
    if (sc->n_del >= RATE_PLAN_MAX)
        return NSBC_ERR;
    snprintf(sc->del_keys[sc->n_del].prefix, sizeof(sc->del_keys[sc->n_del].prefix),
             "%s", r->prefix);
    sc->del_keys[sc->n_del].plan_id = r->rate_plan_id;
    sc->n_del++;
    return NSBC_OK;
}

/* 全量替换费率条目：plan_entries=0 → 全局条目（plan 0）；1 → 所有费率组条目
 * F#14：先离线解析校验临时数组（非法即拒，绝不清旧表）；落表采用“先 upsert 新条目 →
 * 再删快照外旧 key → 再 upsert 回补”的无全局空窗方式，避免先 clear 后逐条插导致计费空窗。 */
static int rl_rate_reload(cmd_ctx_t *c, int argc, char **argv, int plan_entries)
{
    billing_t *b = rl_billing();
    if (b == NULL) {
        c->io_printf(c->io_ud, "ERR billing not initialized\n");
        return NSBC_NOENT;
    }
    char *json = rl_join_json(argc, argv);
    if (json == NULL) {
        c->io_printf(c->io_ud, "ERR usage: %s.reload <json array>\n",
                     plan_entries ? "rate_plan_entries" : "rate");
        return NSBC_INVAL;
    }
    cJSON *arr = cJSON_Parse(json);
    free(json);
    if (arr == NULL || !cJSON_IsArray(arr)) {
        if (arr != NULL) cJSON_Delete(arr);
        c->io_printf(c->io_ud, "ERR %s.reload: payload must be a JSON array\n",
                     plan_entries ? "rate_plan_entries" : "rate");
        return NSBC_INVAL;
    }

    int arr_n = cJSON_GetArraySize(arr);
    rate_entry_t *list = NULL;
    if (arr_n > 0) {
        list = (rate_entry_t *)calloc((size_t)arr_n, sizeof(*list));
        if (!list) {
            cJSON_Delete(arr);
            c->io_printf(c->io_ud, "ERR %s.reload: out of memory\n",
                         plan_entries ? "rate_plan_entries" : "rate");
            return NSBC_NOMEM;
        }
    }

    int valid = 0, skipped = 0;
    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        rate_entry_t r;
        if (!cJSON_IsObject(it)) { skipped++; continue; }
        rl_fill_rate(it, &r, plan_entries);
        /* 与 rate_upsert 校验口径一致，先离线校验 */
        if (r.prefix[0] == '\0' || r.unit_price_uc < 0 ||
            r.price_per_min_uc < 0 || r.bill_inc_s <= 0) {
            skipped++;
            continue;
        }
        /* 同 (prefix, rate_plan_id, direction) 去重（与 rate_upsert 覆盖语义一致） */
        int dup = 0;
        for (int k = 0; k < valid; ++k) {
            if (list[k].rate_plan_id == r.rate_plan_id &&
                list[k].direction == r.direction &&
                strcmp(list[k].prefix, r.prefix) == 0) {
                list[k] = r;
                dup = 1;
                break;
            }
        }
        if (!dup) list[valid++] = r;
    }
    cJSON_Delete(arr);

    /* 非空输入但存在非法/被跳过条目（含全部非法）→ 拒绝整批并保留旧表 */
    if (arr_n > 0 && (valid == 0 || skipped > 0)) {
        free(list);
        c->io_printf(c->io_ud,
                     "ERR %s.reload rejected: invalid entries (skipped=%d), old table kept\n",
                     plan_entries ? "rate_plan_entries" : "rate", skipped);
        log_audit("oam", "control-config-reload",
                  "module=%s result=err reason=invalid_entries skipped=%d",
                  plan_entries ? "rate_plan_entries" : "rate", skipped);
        return NSBC_INVAL;
    }

    obs_control_admin_lock();
    rl_rate_scan_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.plan_entries = plan_entries;
    sc.list = list;
    sc.n_list = valid;

    bill_foreach_rate(b, rl_rate_scan_cb, &sc);
    if (sc.keep_n + valid > RATE_PLAN_MAX) {
        obs_control_admin_unlock();
        free(list);
        c->io_printf(c->io_ud,
                     "ERR %s.reload capacity exceeded (need=%d max=%d), old table kept\n",
                     plan_entries ? "rate_plan_entries" : "rate",
                     sc.keep_n + valid, (int)RATE_PLAN_MAX);
        log_audit("oam", "control-config-reload",
                  "module=%s result=err reason=nospc", plan_entries ? "rate_plan_entries" : "rate");
        return NSBC_NOSPC;
    }

    int rc = NSBC_OK;
    int loaded = 0;
    for (int i = 0; i < valid; ++i) {
        int urc = rate_upsert(b, &list[i]);
        if (urc != NSBC_OK) { rc = urc; break; }
        loaded++;
    }

    if (rc == NSBC_OK) {
        /* 删除快照之外的旧条目并回补可能同 key 的新条目 */
        sc.del_keys = calloc(RATE_PLAN_MAX, sizeof(*sc.del_keys));
        if (sc.del_keys) {
            sc.collect_del = 1;
            bill_foreach_rate(b, rl_rate_scan_cb, &sc);
            for (int i = 0; i < sc.n_del; ++i)
                rate_delete(b, sc.del_keys[i].prefix, sc.del_keys[i].plan_id);
            free(sc.del_keys);
            for (int i = 0; i < valid; ++i) {
                int urc = rate_upsert(b, &list[i]);
                if (urc != NSBC_OK && rc == NSBC_OK) rc = urc;
            }
        } else {
            /* 无法分配删除清单时退回直接报错，不再继续误删 */
            rc = NSBC_NOMEM;
        }
    }
    obs_control_admin_unlock();
    free(list);

    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR %s.reload failed rc=%d loaded=%d\n",
                     plan_entries ? "rate_plan_entries" : "rate", rc, loaded);
        log_audit("oam", "control-config-reload",
                  "module=%s result=err rc=%d", plan_entries ? "rate_plan_entries" : "rate", rc);
        return rc;
    }

    c->io_printf(c->io_ud, "OK %s.reload loaded=%d skipped=%d\n",
                 plan_entries ? "rate_plan_entries" : "rate", loaded, skipped);
    llog(LOG_INFO, "oam", "%s.reload loaded=%d skipped=%d",
         plan_entries ? "rate_plan_entries" : "rate", loaded, skipped);
    log_audit("oam", "control-config-reload",
              "module=%s result=ok n=%d", plan_entries ? "rate_plan_entries" : "rate", loaded);
    return NSBC_OK;
}

static int cmd_rate_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    return rl_rate_reload(c, argc, argv, 0);
}

static int cmd_rate_plan_entries_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    return rl_rate_reload(c, argc, argv, 1);
}

static int cmd_accounts_reload(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    billing_t *b = rl_billing();
    if (b == NULL) {
        c->io_printf(c->io_ud, "ERR billing not initialized\n");
        return NSBC_NOENT;
    }
    char *json = rl_join_json(argc, argv);
    if (json == NULL) {
        c->io_printf(c->io_ud, "ERR usage: accounts.reload <json array>\n");
        return NSBC_INVAL;
    }
    obs_control_admin_lock();
    int rc = account_reload_json(b, json);
    obs_control_admin_unlock();
    free(json);
    if (rc == NSBC_OK) {
        c->io_printf(c->io_ud, "OK accounts.reload success\n");
        log_audit("oam", "control-config-reload", "module=accounts result=ok");
    } else {
        c->io_printf(c->io_ud, "ERR accounts.reload rc=%d\n", rc);
        log_audit("oam", "control-config-reload", "module=accounts result=err rc=%d", rc);
    }
    return rc;
}

/* ---- no-op reload handler：Core 端暂不消费 route_groups / ha_groups / ivr_menus ----
 * 这些模块的内存结构未来由 Core 自己接管，但当前 Web DB 是权威数据源。
 * 命令仍然注册以便 Web 侧 UDS 链路可通（reload 按钮点了能收到 OK）。 */

static int cmd_reload_noop(cmd_ctx_t *c, int argc, char **argv, void *ud) {
    (void)argv;
    const char *module = (const char *)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 2) {
        c->io_printf(c->io_ud, "ERR usage: %s.reload <json>\n", module);
        return NSBC_INVAL;
    }
    /* 日志：reload 请求到达，但 Core 端暂不消费这张表（Web DB 为准） */
    c->io_printf(c->io_ud, "OK %s.reload accepted (no-op — Web DB authoritative)\n", module);
    return NSBC_OK;
}

/* ---- 座席置忙 / 状态查询（cc.*）----
 * 置忙后该分机立即从队列选路候选中排除；忙线中的通话不受影响。
 * tenant 传 "*" 表示不限定租户（仅 list 有效）。
 */
static const char *cc_tenant_arg(const char *a)
{
    return (a == NULL || strcmp(a, "*") == 0) ? "" : a;
}

static int cmd_cc_agent_pause(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    nsbc_ctx_t *ctx;
    int reason = CQ_EXT_REASON_BREAK;
    int rc;
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 3) {
        c->io_printf(c->io_ud,
            "ERR usage: cc.agent_pause <tenant|*> <ext> [reason 1=break 2=training 3=other]\n");
        return NSBC_INVAL;
    }
    if (argc >= 4) reason = atoi(argv[3]);
    if (reason <= CQ_EXT_REASON_NONE) reason = CQ_EXT_REASON_BREAK;
    /* 置忙必须落到具体租户：队列选路按 q->tenant 查状态，tenant 为空/通配
     * 只会写进 "" 条目，永远匹配不上，成为静默无效操作。 */
    if (argv[1][0] == '\0' || strcmp(argv[1], "*") == 0) {
        c->io_printf(c->io_ud, "ERR tenant required for pause (got '%s')\n",
                     argv[1]);
        return NSBC_INVAL;
    }
    ctx = nsbc_get_ctx();
    if (!ctx || !ctx->cq_mgr) {
        c->io_printf(c->io_ud, "ERR callcenter not ready\n");
        return NSBC_AGAIN;
    }
    rc = cq_ext_pause((cc_mgr_t *)ctx->cq_mgr, cc_tenant_arg(argv[1]),
                      argv[2], reason);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR cc.agent_pause rc=%d (tenant=%s ext=%s)\n",
                     rc, argv[1], argv[2]);
        return rc;
    }
    c->io_printf(c->io_ud, "OK ext %s paused reason=%d\n", argv[2], reason);
    log_audit("oam", "cc-agent-pause", "tenant=%s ext=%s reason=%d result=ok",
              argv[1], argv[2], reason);
    return NSBC_OK;
}

static int cmd_cc_agent_resume(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    nsbc_ctx_t *ctx;
    int rc;
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 3) {
        c->io_printf(c->io_ud, "ERR usage: cc.agent_resume <tenant|*> <ext>\n");
        return NSBC_INVAL;
    }
    if (argv[1][0] == '\0' || strcmp(argv[1], "*") == 0) {
        c->io_printf(c->io_ud, "ERR tenant required for resume (got '%s')\n",
                     argv[1]);
        return NSBC_INVAL;
    }
    ctx = nsbc_get_ctx();
    if (!ctx || !ctx->cq_mgr) {
        c->io_printf(c->io_ud, "ERR callcenter not ready\n");
        return NSBC_AGAIN;
    }
    rc = cq_ext_resume((cc_mgr_t *)ctx->cq_mgr, cc_tenant_arg(argv[1]), argv[2]);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR cc.agent_resume rc=%d (tenant=%s ext=%s)\n",
                     rc, argv[1], argv[2]);
        return rc;
    }
    c->io_printf(c->io_ud, "OK ext %s resumed\n", argv[2]);
    log_audit("oam", "cc-agent-resume", "tenant=%s ext=%s result=ok",
              argv[1], argv[2]);
    return NSBC_OK;
}

static int cmd_cc_agent_state(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    nsbc_ctx_t *ctx;
    cq_ext_state_t st;
    int rc;
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    if (argc < 3) {
        c->io_printf(c->io_ud, "ERR usage: cc.agent_state <tenant|*> <ext>\n");
        return NSBC_INVAL;
    }
    ctx = nsbc_get_ctx();
    if (!ctx || !ctx->cq_mgr) {
        c->io_printf(c->io_ud, "ERR callcenter not ready\n");
        return NSBC_AGAIN;
    }
    rc = cq_ext_get((cc_mgr_t *)ctx->cq_mgr, cc_tenant_arg(argv[1]), argv[2], &st);
    if (rc != NSBC_OK) {
        c->io_printf(c->io_ud, "ERR ext %s not tracked\n", argv[2]);
        return rc;
    }
    c->io_printf(c->io_ud,
                 "OK tenant=%s ext=%s busy=%d paused=%d reason=%d since_ms=%llu\n",
                 cc_tenant_arg(argv[1]), argv[2], st.busy, st.paused,
                 st.pause_reason, (unsigned long long)st.since_ms);
    return NSBC_OK;
}

static int cmd_cc_agent_list(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    nsbc_ctx_t *ctx;
    char *buf;
    int n;
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;
    ctx = nsbc_get_ctx();
    if (!ctx || !ctx->cq_mgr) {
        c->io_printf(c->io_ud, "ERR callcenter not ready\n");
        return NSBC_AGAIN;
    }
    /* 32768 个分机 × ~150B（含 tenant/ext/数字）≈ 5MB；OAM 低频命令，
     * 允许一次性分配。取 6MB 给最坏情况留余量。 */
    buf = (char *)malloc(6 * 1024 * 1024);
    if (!buf) {
        c->io_printf(c->io_ud, "ERR OOM\n");
        return NSBC_NOMEM;
    }
    n = cq_ext_list_json((cc_mgr_t *)ctx->cq_mgr,
                         argc >= 2 ? cc_tenant_arg(argv[1]) : "",
                         buf, 6 * 1024 * 1024);
    if (n < 0) {
        c->io_printf(c->io_ud, "ERR cc.agent_list rc=%d (too many agents)\n", n);
        free(buf);
        return n;
    }
    /* ctl_io_printf 每次 vsnprintf 只有 4096B，大 JSON 一次输出会被静默截断
     * （Web 侧 JSON 解析失败）。按 3KB 分块顺序写，客户端按帧重组。 */
    c->io_printf(c->io_ud, "OK ");
    for (int off = 0; off < n; off += 3072) {
        int chunk = n - off;
        if (chunk > 3072) chunk = 3072;
        c->io_printf(c->io_ud, "%.*s", chunk, buf + off);
    }
    c->io_printf(c->io_ud, "\n");
    free(buf);
    return NSBC_OK;
}

/* ---- 模块 init：注册到 cmd_reg（obs_control.c 持有） ---- */

void reload_commands_register(cmd_reg_t *reg)
{
    if (!reg) return;
    cmd_desc_t descs[] = {
        /* ---- reload 热加载 ---- */
        { "extensions.reload",     "Reload extensions from JSON (Web→core push)",     "reload", CMD_L2_ADMIN, cmd_extensions_reload, NULL },
        { "gateways.reload",       "Reload gateways from JSON",                       "reload", CMD_L2_ADMIN, cmd_gateways_reload,   NULL },
        { "trunks.reload",         "Reload trunks from JSON (trunk_t)",               "reload", CMD_L2_ADMIN, cmd_trunks_reload,     NULL },
        { "dialplan-rules.reload", "Reload dialplan rules from JSON (dp_rule)",       "reload", CMD_L2_ADMIN, cmd_dialplan_rules_reload, NULL },
        { "queues.reload",         "Reload ACD queues from JSON (cc_mgr)",            "reload", CMD_L2_ADMIN, cmd_queues_reload,     NULL },
        { "conference.reload",     "Reload conference rooms from JSON (conf_mgr)",    "reload", CMD_L2_ADMIN, cmd_conference_reload, NULL },
        { "profiles.reload",       "Reload SIP profiles RCU atomic replace",          "reload", CMD_L2_ADMIN, cmd_profiles_reload,   NULL },
        { "ha.reload",             "Reload HA groups (Web DB authoritative)",         "reload", CMD_L2_ADMIN, cmd_reload_noop, (void*)"ha" },
        { "ivr.reload",            "Reload IVR menus from JSON (nodes JSON tree)",    "reload", CMD_L2_ADMIN, cmd_ivr_reload,     NULL },
        { "route_groups.reload",   "Reload route groups (Web DB authoritative)",      "reload", CMD_L2_ADMIN, cmd_reload_noop, (void*)"route_groups" },

        /* 计费三表：真落 billing_t（费率全量替换 + 账户全量 upsert）。
         * 之前是 no-op，导致 Web 推下来的费率/账户全丢，计费完全不生效。 */
        /* ⚠️ 命令名必须和 Rust CoreApi reload_via_uds(cmd_name) 的 cmd_name 精确匹配！ */
        { "rate.reload",           "Reload rates from JSON into billing_t",            "reload", CMD_L2_ADMIN, cmd_rate_reload, NULL },
        { "accounts.reload",       "Reload accounts from JSON into billing_t",         "reload", CMD_L2_ADMIN, cmd_accounts_reload, NULL },
        { "rate_plans.reload",     "Reload rate plans (no-op — C 只需明细)",            "reload", CMD_L2_ADMIN, cmd_reload_noop, (void*)"rate_plans" },
        { "rate_plan_entries.reload","Reload rate plan entries from JSON into billing_t","reload", CMD_L2_ADMIN, cmd_rate_plan_entries_reload, NULL },
        /* security.blacklist.reload 由 security.c 自己注册 — 不在本表重复 */

        /* ---- show 只读查询 ---- */
        { "profiles.list",         "List loaded SIP profiles",                        "show", CMD_L1_MONITOR, cmd_profiles_list,    NULL },
        { "trunks.list",           "List loaded trunks and groups from route_table",  "show", CMD_L1_MONITOR, cmd_trunks_list,      NULL },
        { "dialplan.show",         "List active dialplan rules",                      "show", CMD_L1_MONITOR, cmd_dialplan_show,    NULL },

        /* ---- 座席置忙 / 状态（队列选路过滤）---- */
        { "cc.agent_pause",        "Pause a queue agent (break/training/other)",      "control", CMD_L2_ADMIN, cmd_cc_agent_pause,  NULL },
        { "cc.agent_resume",       "Resume a paused queue agent",                     "control", CMD_L2_ADMIN, cmd_cc_agent_resume, NULL },
        { "cc.agent_state",        "Show one extension busy/pause state",             "show", CMD_L1_MONITOR, cmd_cc_agent_state,  NULL },
        { "cc.agent_list",         "List tracked extension states (JSON)",            "show", CMD_L1_MONITOR, cmd_cc_agent_list,   NULL },
    };
    for (size_t i = 0; i < sizeof(descs)/sizeof(descs[0]); ++i)
        cmd_register(reg, &descs[i]);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
