/* 拓扑隐藏——完整实现（REQ-SEC-004，P0 2026-12-02 接线批）
 *
 * 接线点：
 *   ingress: b2b_on_rx sip_parse_ex 后 — 对 sip_msg_t hdrs[] 做 in-place 剥离
 *   egress : sip_txn.c t_send 前 — 对 wire-format buf 做 raw 行级剥离
 *
 * sip_msg_t 头存储结构（sip_parser.c 定义）：
 *   hdrs[SIP_MAX_HDRS] — sip_hdr_t inline 数组（sip_msg_t 内联，不是指针）
 *   by_type[SIP_H__COUNT] — 指向 hdrs[] 中"第一个该类型头"的指针
 *   next_same — 头的"下一个同类型头"的 hdrs[] 绝对数组索引（-1 表末尾）
 *   nhdrs — 有效头总数（重建后 hdrs[0..nhdrs-1] 紧凑存放全部活头）
 *
 * 剥离算法：
 *   1. 沿 by_type[ht] + next_same 链或扫描 hdrs[] 收集所有待剥离头的数组下标
 *   2. hdrs[i].type 置 SIP_H_UNKNOWN（同时零 name/value/parsed）
 *   3. 原地压实：非 UNKNOWN 活头按原顺序移到 hdrs[0..k-1]，尾部旧槽清零置 UNKNOWN
 *   4. 在紧凑数组上重建 by_type[]、next_same[]（绝对下标）并设 nhdrs = k
 *
 * 这样下游 sip_hdr_get/sip_hdr_next/handle_new_invite 等看到的就是剥干净后的
 * hdrs[] — 完全不需要重建 msg->buf（b2b 不依赖 buf 做后续判断）。
 *
 * egress wire-format 剥离：逐行扫描原始 SIP buffer，按头名（"Via:"/"Record-Route:"/
 * "Server:"/"User-Agent:"/"P-Asserted-Identity:"/"Organization:"）过滤，重建 buf。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "topo_hide.h"
#include "app_ctx.h"
#include "cfg.h"
#include "log.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#define TOPO_DEFAULT_UA "NSBC"
#define TOPO_MAX_STRIP  16   /* 单类型最多剥离 16 个头（足够 Via/P-Route 链） */

/* ---- forward decls ---- */
static void topo_rebuild_hdr_index(sip_msg_t *msg);  /* L180 调用，定义在 L233+ */

static cfg_t *topo_cfg(void)
{
    nsbc_ctx_t *ctx = nsbc_get_ctx();
    return ctx ? ctx->cfg : NULL;
}

/* ---- 运行时策略（cfg 热加载后刷新）---- */
static topo_pol_t g_pol;
static int g_pol_loaded = 0;

static void topo_load_cfg(void)
{
    topo_policy_default(&g_pol);
    cfg_t *c = topo_cfg();
    if (!c) { g_pol_loaded = 1; return; }

    int bv = 0;
    const char *sv = NULL;

    /* 覆盖 cfg 值（CGF_HOT 项，热加载即时生效）*/
    if (cfg_get_str(c, "sip.user_agent", &sv, NULL) == 0 && sv && *sv)
        snprintf(g_pol.user_agent, sizeof(g_pol.user_agent), "%s", sv);
    sv = NULL;
    if (cfg_get_str(c, "sip.topo_hide.edge_name", &sv, NULL) == 0 && sv && *sv)
        snprintf(g_pol.edge_name, sizeof(g_pol.edge_name), "%s", sv);
    sv = NULL;
    if (cfg_get_str(c, "sip.topo_hide.trusted_net_cidr", &sv, NULL) == 0 && sv)
        snprintf(g_pol.trusted_net_cidr, sizeof(g_pol.trusted_net_cidr), "%s", sv);

    bv = 0; cfg_get_bool(c, "sip.topo_hide.strip_via_branch", &bv, NULL);
    g_pol.strip_via_branch = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.strip_record_route", &bv, NULL);
    g_pol.strip_record_route = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.strip_p_headers", &bv, NULL);
    g_pol.strip_p_headers = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.privacy_id", &bv, NULL);
    g_pol.privacy_id = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.privacy_critical", &bv, NULL);
    g_pol.privacy_critical = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.strip_server_ua", &bv, NULL);
    g_pol.strip_server_ua = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.strip_fingerprints", &bv, NULL);
    g_pol.strip_fingerprints = bv;
    bv = 0; cfg_get_bool(c, "sip.topo_hide.rewrite_contact", &bv, NULL);
    g_pol.rewrite_contact = bv;

    /* privacy_mode（P4-3）：RFC 3323 多模式。如果 privacy_mode=none 但 privacy_id=1（legacy），
     * 则用 legacy boolean 推导出 mode = privacy_critical ? "id;critical" : "id" */
    sv = NULL;
    cfg_get_str(c, "sip.topo_hide.privacy_mode", &sv, NULL);
    if (sv && *sv) {
        snprintf(g_pol.privacy_mode, sizeof(g_pol.privacy_mode), "%s", sv);
    } else if (g_pol.privacy_id || g_pol.privacy_critical) {
        snprintf(g_pol.privacy_mode, sizeof(g_pol.privacy_mode), "%s",
                 g_pol.privacy_critical ? "id;critical" : "id");
    } else {
        snprintf(g_pol.privacy_mode, sizeof(g_pol.privacy_mode), "none");
    }

    g_pol_loaded = 1;
}

const topo_pol_t *topo_policy_get(void)
{
    if (!g_pol_loaded) topo_load_cfg();
    return &g_pol;
}

int topo_enabled(void)
{
    if (!g_pol_loaded) topo_load_cfg();
    cfg_t *c = topo_cfg();
    int bv = 0;
    if (c) cfg_get_bool(c, "sip.topo_hide.enabled", &bv, NULL);
    return bv;
}

void topo_policy_default(topo_pol_t *p)
{
    if (p == NULL) return;
    memset(p, 0, sizeof(*p));
    p->strip_via_branch   = 1;
    p->strip_record_route = 1;
    p->strip_server_ua    = 1;
    p->strip_p_headers    = 1;
    p->rewrite_contact    = 0;
    p->privacy_id         = 0;
    p->privacy_critical   = 0;
    p->strip_fingerprints = 0;
    snprintf(p->user_agent, sizeof(p->user_agent), "%s", TOPO_DEFAULT_UA);
}

static int any_mutation(const topo_pol_t *p)
{
    return p->strip_via_branch || p->strip_record_route ||
           p->rewrite_contact || p->strip_server_ua ||
           p->strip_p_headers || p->strip_fingerprints ||
           p->privacy_id || p->privacy_critical ||
           p->edge_name[0] != '\0';
}

/* ---- sip_msg_t hdrs[] 剥离原语 ---- */

/* P3-3：批量剥多种头类型。一次 collect + 一次 rebuild，比多次单 type strip 高效。
 * types[] 数组：要剥的头类型列表；n_types 长度。
 * 返回：总剥掉头数；非法参数返回 NSBC_INVAL。*/
int topo_strip_headers(sip_msg_t *msg, const sip_hdr_type_t *types, int n_types)
{
    if (!msg || !types || n_types <= 0) return NSBC_INVAL;

    /* 构建 type mask（数组 idx = type，值=1 表示要剥）*/
    unsigned char mask[SIP_H__COUNT];
    memset(mask, 0, sizeof(mask));
    for (int i = 0; i < n_types; ++i) {
        sip_hdr_type_t t = types[i];
        if (t > SIP_H_UNKNOWN && t < SIP_H__COUNT)
            mask[t] = 1;
    }

    /* 第一遍：收集所有要剥的 hdrs[] 下标 */
    int strip_idx[TOPO_MAX_STRIP * 4];
    int n_strip = 0;
    for (int i = 0; i < msg->nhdrs && n_strip < (int)(sizeof(strip_idx)/sizeof(strip_idx[0])); ++i) {
        if (mask[msg->hdrs[i].type])
            strip_idx[n_strip++] = i;
    }
    if (n_strip == 0) return 0;

    /* 第二遍：全部置 UNKNOWN */
    for (int i = 0; i < n_strip; ++i) {
        sip_hdr_t *sh = &msg->hdrs[strip_idx[i]];
        sh->type = SIP_H_UNKNOWN;
        sh->name.p = NULL; sh->name.len = 0;
        sh->value.p = NULL; sh->value.len = 0;
        sh->next_same = -1;
        sh->parsed = 0;
    }

    /* O(N) 重建 */
    topo_rebuild_hdr_index(msg);
    llog(LOG_DEBUG, "topo", "strip batch n_types=%d count=%d remaining_nhdrs=%d",
         n_types, n_strip, msg->nhdrs);
    return n_strip;
}

int topo_strip_header(sip_msg_t *msg, sip_hdr_type_t ht)
{
    if (msg == NULL || ht <= SIP_H_UNKNOWN || ht >= SIP_H__COUNT)
        return NSBC_INVAL;

    /* Step 1: 收集所有待剥离头的数组下标 */
    int strip_idx[TOPO_MAX_STRIP];
    int n_strip = 0;
    sip_hdr_t *h = msg->by_type[ht];
    while (h && n_strip < TOPO_MAX_STRIP) {
        int idx = (int)(h - msg->hdrs);
        strip_idx[n_strip++] = idx;
        /* 算 next 指针 */
        if (h->next_same < 0) break;
        sip_hdr_t *next = msg->hdrs + h->next_same;
        h = next;
    }
    if (n_strip == 0)
        return NSBC_NOENT;

    /* Step 2: 标记为 UNKNOWN */
    for (int i = 0; i < n_strip; ++i) {
        sip_hdr_t *sh = &msg->hdrs[strip_idx[i]];
        sh->type = SIP_H_UNKNOWN;
        sh->name.p = NULL; sh->name.len = 0;
        sh->value.p = NULL; sh->value.len = 0;
        sh->next_same = -1;
        sh->parsed = 0;
    }

    /* Step 3+4: 重建 by_type[] + next_same[] + nhdrs（公共实现）*/
    topo_rebuild_hdr_index(msg);

    llog(LOG_DEBUG, "topo", "strip hdr_type=%d count=%d remaining_nhdrs=%d",
         (int)ht, n_strip, msg->nhdrs);
    return n_strip;
}

/* ---- 公共：重建 by_type[] / next_same[] / nhdrs（O(N)） ----
 * 先原地压实：把非 UNKNOWN 活头按原顺序紧排到 hdrs[0..k-1] 并清空尾部旧槽，
 * 恢复解析器“hdrs[0..nhdrs-1] 全为有效头”的紧凑不变量（剥头只打 UNKNOWN 洞时，
 * 若把 nhdrs 直接写成计数会让尾部活头落在 nhdrs 之外，下轮扫描被截断丢失）。
 * 再在紧凑数组上单趟用 tail[t] 挂链重建 by_type 与 next_same（hdrs[] 绝对下标）。*/
static void topo_rebuild_hdr_index(sip_msg_t *msg)
{
    sip_hdr_t *tail[SIP_H__COUNT];   /* 每种类型链的末尾指针 */
    int nhdrs = 0;

    for (int i = 0; i < SIP_H__COUNT; ++i) {
        msg->by_type[i] = NULL;
        tail[i] = NULL;
    }

    /* 原地压实活头（sip_hdr_t 内指针均指向 msg->buf 或静态区，结构体拷贝安全） */
    int old_nhdrs = msg->nhdrs;
    for (int i = 0; i < old_nhdrs; ++i) {
        if (msg->hdrs[i].type == SIP_H_UNKNOWN) continue;
        if (i != nhdrs)
            msg->hdrs[nhdrs] = msg->hdrs[i];
        ++nhdrs;
    }
    for (int i = nhdrs; i < old_nhdrs; ++i) {
        memset(&msg->hdrs[i], 0, sizeof(msg->hdrs[i]));
        msg->hdrs[i].type = SIP_H_UNKNOWN;
        msg->hdrs[i].next_same = -1;
    }

    /* 紧凑数组单趟挂链：tail[t] 的下一个同类型头的下标即 next_same */
    for (int i = 0; i < nhdrs; ++i) {
        sip_hdr_t *cur = &msg->hdrs[i];
        sip_hdr_type_t t = cur->type;
        if (t <= SIP_H_UNKNOWN || t >= SIP_H__COUNT) continue;
        cur->next_same = -1;
        if (msg->by_type[t] == NULL) {
            msg->by_type[t] = cur;
        } else {
            tail[t]->next_same = i;
        }
        tail[t] = cur;
    }
    msg->nhdrs = nhdrs;
}

/* ---- P2-1：Via 精细化 —— 保留首跳，剥下游 + 清 NAT 参数 ----
 *
 * 入向 Via 链（从对端 → nsbc → ...）：
 *   Via[0] = 最近对端（UA/Proxy 宣告地址）—— **保留**，仅清 NAT 泄露参数：
 *            via.received（真实源 IP，NAT 前）+ via.rport（真实源端口，NAT 前）
 *   Via[1..N] = 中间代理链（内网 Route 泄露）—— **全部置 UNKNOWN**
 *
 * 为什么只清 received/rport：via.host / via.port / via.branch / via.transport 是
 * nsbc 正常处理 INVITE/WITHIN/ACK 必须的路由信息（via.branch 是 response routing key）。
 * 只剥 NAT 泄露参数。
 */
static int topo_via_refine_keep_first(sip_msg_t *msg)
{
    if (!msg) return NSBC_INVAL;
    sip_hdr_t *h = msg->by_type[SIP_H_VIA];
    if (!h) return NSBC_NOENT;

    int first = 1;
    int n_strip = 0;
    while (h) {
        /* 保存 next_same 链下标（操作 h 之后再找 next，重建会改链）*/
        int next_idx = h->next_same;
        sip_hdr_t *next_h = (next_idx >= 0) ? &msg->hdrs[next_idx] : NULL;

        if (first) {
            /* 保留首跳：清 NAT 泄露参数 */
            memset(&h->u.via.received, 0, sizeof(sip_tok_t));
            memset(&h->u.via.rport, 0, sizeof(sip_tok_t));
            /* value.p 不动 —— 原始字符串里的 "received=..." 还在，但 downstream 读 via.received 时 len=0
             * 就当作没泄露。如果后面需要精确到 value 字符串也剥掉 received= 参数，需要改 msg->buf const，P3。*/
            first = 0;
        } else {
            /* 下游 Via：置 UNKNOWN */
            h->type = SIP_H_UNKNOWN;
            h->name.p = NULL; h->name.len = 0;
            h->value.p = NULL; h->value.len = 0;
            h->parsed = 0;
            n_strip++;
        }
        h = next_h;
    }

    /* 仅在确实剥掉下游 Via 时重建 by_type / next_same / nhdrs */
    if (n_strip > 0)
        topo_rebuild_hdr_index(msg);
    llog(LOG_DEBUG, "topo", "via refine: keep first, stripped downstream=%d", n_strip);
    return n_strip;
}

/* ---- P4-4：topo_hdr_take_slot 加同 type 旧槽复用 ----
 * 优先找同 type 的旧槽（如果已经注入过 SIP_H_PRIVACY，重用它而不是占新 UNKNOWN 槽），
 * 否则再找第一个 UNKNOWN 槽。这样隐私头不会把 SIP_MAX_HDRS 撑满。*/
static int topo_hdr_take_slot(sip_msg_t *msg, sip_hdr_type_t type,
                               const char *name_buf, const char *value_buf)
{
    if (!msg || !name_buf || !value_buf) return -1;
    /* 优先：同 type 已有槽 —— 直接更新 value（更省槽）*/
    sip_hdr_t *existing = msg->by_type[type];
    if (existing && existing->name.p) {
        /* 覆盖 value（name 保持原）*/
        existing->value.p = value_buf;
        existing->value.len = strlen(value_buf);
        existing->parsed = 0;
        return (int)(existing - msg->hdrs);
    }
    /* 次选：第一个 UNKNOWN 槽 */
    for (int i = 0; i < SIP_MAX_HDRS; ++i) {
        sip_hdr_t *s = &msg->hdrs[i];
        if (s->type == SIP_H_UNKNOWN && s->name.p == NULL) {
            s->type = type;
            s->name.p = name_buf;
            s->name.len = strlen(name_buf);
            s->value.p = value_buf;
            s->value.len = strlen(value_buf);
            s->parsed = 0;
            s->next_same = -1;
            if (i >= msg->nhdrs) msg->nhdrs = i + 1;
            /* 挂入 by_type 链末尾 */
            sip_hdr_t *tail = msg->by_type[type];
            if (!tail) {
                msg->by_type[type] = s;
            } else {
                while (tail->next_same >= 0) tail = &msg->hdrs[tail->next_same];
                tail->next_same = i;
            }
            return i;
        }
    }
    return -1;   /* SIP_MAX_HDRS 槽满 */
}

/* ---- P2-2：匿名化 P-Asserted-Identity ----
 * 如果存在 P-Asserted-Identity 头 → parsed.addr.uri.host 置 0（len=0 表示空）
 * + display 置 "Anonymous"（塞 static buffer）。
 * 下游读 h->u.addr.uri.host.len → 0 就当作匿名 caller，不再泄露真实号/域。*/
static int topo_pai_anonymize(sip_msg_t *msg)
{
    if (!msg) return NSBC_INVAL;
    sip_hdr_t *pai = msg->by_type[SIP_H_P_ASSERTED_IDENTITY];
    if (!pai) return NSBC_NOENT;
    /* 清空 uri.host / uri.user（私密信息）*/
    memset(&pai->u.addr.uri.user, 0, sizeof(sip_tok_t));
    memset(&pai->u.addr.uri.host, 0, sizeof(sip_tok_t));
    memset(&pai->u.addr.uri.port, 0, sizeof(sip_tok_t));
    /* display 置 "Anonymous"（用 static buffer 持有）*/
    static char anon_disp[] = "Anonymous";
    pai->u.addr.display.p = anon_disp;
    pai->u.addr.display.len = strlen(anon_disp);
    pai->parsed = 1;   /* 标记深解析有效 */
    return 1;
}

/* ---- P4-3：按 privacy_mode 选择 Privacy 头值 + 按 mode 匿名化 PAI ----
 *
 * RFC 3323 隐私模式：
 *   "none"          — 不匿名（不注入 Privacy 头，PAI 原样保留）
 *   "id"            — 匿名化 PAI（display=Anonymous + host/port/user 全清）
 *   "user"          — 只隐藏 userinfo（PAI user 清 0，host 保留 — 运营商域间 relay 需要）
 *   "critical"      — 等价 "id;critical"
 *   "id;critical"   — 最强：匿名化 + 隐私不满足时应 424
 *
 * 返回：
 *   NSBC_OK        — 正常，继续
 *   NSBC_PRIVACY_424 — P4-1：critical 模式 + 无法满足隐私 → 调用方应返回 424 */
static int topo_privacy_apply(sip_msg_t *msg, const topo_pol_t *p)
{
    if (!p || !msg) return NSBC_INVAL;
    const char *mode = p->privacy_mode;
    if (!mode || !*mode || !strcmp(mode, "none"))
        return NSBC_OK;   /* 无隐私要求 */

    int need_critical = strstr(mode, "critical") != NULL;
    int need_id       = strstr(mode, "id") != NULL;
    int need_user     = strstr(mode, "user") != NULL;

    /* 取当前 PAI 头 */
    sip_hdr_t *pai = msg->by_type[SIP_H_P_ASSERTED_IDENTITY];

    /* id 模式：全匿名 */
    if (need_id) {
        if (!pai && need_critical) {
            /* critical + 无 PAI → 无法满足 "id" 模式（隐私强制匿名但没有 caller identity）
             * RFC 3323 §3 "Proxy Behavior with Privacy Header"：
             * 如果不能满足请求的隐私要求，必须拒绝该请求。返回 NSBC_PRIVACY_424。
             * 这是最严格的保护：对端明确要求匿名 nsbc 不允许裸号暴露 */
            llog(LOG_WARN, "topo", "privacy critical+id but no PAI → 424 Failed Dependency");
            return NSBC_PRIVACY_424;
        }
        topo_pai_anonymize(msg);
    } else if (need_user) {
        /* user 模式：只清 userinfo */
        if (pai) {
            memset(&pai->u.addr.uri.user, 0, sizeof(sip_tok_t));
            pai->parsed = 1;
        }
    } else {
        /* 无有效 mode — 直接剥 PAI（legacy 行为）*/
        topo_strip_header(msg, SIP_H_P_ASSERTED_IDENTITY);
    }

    /* 注入 Privacy 头 */
    static char priv_name[] = "Privacy";
    const char *priv_val = mode;
    /* 用 static buffer 保存 mode（cfg 字符串生命周期）*/
    int slot = topo_hdr_take_slot(msg, SIP_H_PRIVACY, priv_name, priv_val);
    if (slot >= 0)
        llog(LOG_DEBUG, "topo", "ingress inject Privacy: %s slot=%d", priv_val, slot);
    else
        llog(LOG_WARN, "topo", "ingress Privacy inject fail: SIP_MAX_HDRS full");
    return NSBC_OK;
}

/* ---- P5-1：Via value 字符串 NAT 泄露参数扩展剥除 ----
 * P4-2 只剥 received/rport（8+5 字符），P5 扩展到 mp/lrport/maddr/received/rport/ttl ——
 * 共 6 个 NAT/中间代理注入的泄露参数（RFC 3261 §18.2.1 / §19.3 + RFC 5626 outbound）。
 * egress wire-format 层调用。
 *
 * 返回 malloc 新字符串（不含头名和 CRLF，只含 value 替换后内容），调用方 free。
 * 不改变 → 返回 NULL。*/
static int topo_via_nat_param_is_leak(const char *seg, size_t seg_len)
{
    /* 找 '=' 之前的 param 名（小写化）*/
    size_t eq = 0;
    while (eq < seg_len && seg[eq] != '=') eq++;
    size_t pname_len = eq;
    if (pname_len == 0 || pname_len > 10) return 0;

    char lc[12];
    size_t lc_n = pname_len < sizeof(lc)-1 ? pname_len : sizeof(lc)-1;
    for (size_t k = 0; k < lc_n; ++k)
        lc[k] = (char)tolower((unsigned char)seg[k]);
    lc[lc_n] = 0;

    switch (lc_n) {
        case 2: return !strncmp(lc, "mp", 2);     /* RFC 5626 outbound */
        case 3: return !strncmp(lc, "ttl", 3);
        case 5: return !strncmp(lc, "rport", 5)
                   || !strncmp(lc, "maddr", 5);
        case 6: return !strncmp(lc, "lrport", 6); /* outbound local rport */
        case 8: return !strncmp(lc, "received", 8);
        default: return 0;
    }
}

/* P0: 零 malloc —— 写调用者提供的 out buffer。
 * 返回 NSBC_OK + out 已填好（len 含 \0）；NSBC_NOMEM 表示 out_cap 不够。
 * 不剥离任何内容时 out 不修改，out_len 返回 0。*/
static int topo_strip_via_nat_params_zc(const char *in, size_t in_len,
                                         char *out, size_t out_cap, size_t *out_len)
{
    if (!in || !*in || !out || out_cap == 0) return NSBC_INVAL;

    size_t w = 0;
    size_t i = 0;
    int changed = 0;
    int first_param = 1;

    while (i < in_len) {
        size_t seg_start = i;
        while (i < in_len && in[i] != ';') i++;
        size_t seg_end = i;
        size_t seg_len = seg_end - seg_start;

        int skip_this = topo_via_nat_param_is_leak(in + seg_start, seg_len);
        if (skip_this) { changed = 1; }

        if (!skip_this) {
            size_t need = seg_len + (first_param ? 0 : 1);  /* ';' + seg */
            if (w + need + 1 > out_cap) return NSBC_NOMEM;
            if (!first_param) out[w++] = ';';
            memcpy(out + w, in + seg_start, seg_len);
            w += seg_len;
            first_param = 0;
        }
        i = seg_end;
        if (i < in_len && in[i] == ';') i++;
    }
    out[w] = 0;
    *out_len = w;
    if (!changed) return NSBC_NOMATCH;   /* 未改内容，调用者应不用 out */
    return NSBC_OK;
}

/* ---- P4-4：topo_hdr_take_slot 换出低优先级 UNKNOWN 槽 ----
 * 当前 SIP_MAX_HDRS 槽全满时 topo_hdr_take_slot 返回 -1。
 * P4 实现：如果已有 SIP_H_PRIVACY 旧槽 → 换出（优先复用自己类型槽）
 * 否则找最后一个 UNKNOWN 槽（上面 topo_hdr_take_slot 用 "第一个 UNKNOWN"，
 * 换出策略相反用 "最后一个"，确保保留顺序）。
 * 改在 topo_hdr_take_slot 内部做 fallback。
 *
 * 实际改：topo_hdr_take_slot 里把 while 循环从 "第一个 UNKNOWN" 改成
 * "优先找同 type 旧槽 → 否则第一个 UNKNOWN" —— 已经在 P3 实现里只找 UNKNOWN，
 * P4 加同 type 旧槽复用逻辑。*/

/* ---- Ingress：入向 sip_msg_t 清洗 ---- */

int topo_ingress(sip_msg_t *msg, const topo_pol_t *p, int trusted)
{
    if (msg == NULL || p == NULL) return NSBC_INVAL;
    if (!any_mutation(p)) return NSBC_OK;

    /* ---- 指纹剥离（无论可信与否都执行）----
     * strip_fingerprints 开启时剥 Server/User-Agent/Organization/Record-Route 指纹；
     * Via 不在此整类剥除（会连响应路由必需的 Via[0] 一起删掉），统一走下方
     * topo_via_refine_keep_first 保留首跳精细化处理。*/
    if (p->strip_fingerprints) {
        static sip_hdr_type_t fingerprint_types[] = {
            SIP_H_SERVER, SIP_H_USER_AGENT, SIP_H_ORGANIZATION,
            SIP_H_RECORD_ROUTE
        };
        if (!trusted)
            topo_strip_headers(msg, fingerprint_types,
                               sizeof(fingerprint_types)/sizeof(fingerprint_types[0]));
        else
            topo_strip_headers(msg, fingerprint_types, 3);   /* trusted：只剥前 3 个指纹头 */
    } else if (p->strip_server_ua) {
        static sip_hdr_type_t server_ua_types[] = {
            SIP_H_SERVER, SIP_H_USER_AGENT, SIP_H_ORGANIZATION
        };
        topo_strip_headers(msg, server_ua_types,
                           sizeof(server_ua_types)/sizeof(server_ua_types[0]));
    }

    /* ---- 路由/拓扑泄露（仅不可信来流剥）---- */
    if (!trusted) {
        if (p->strip_via_branch)
            topo_via_refine_keep_first(msg);   /* Via 精细化：保留首跳 + 清 NAT 参数 */

        if (!p->strip_fingerprints && p->strip_record_route)
            topo_strip_header(msg, SIP_H_RECORD_ROUTE);

        /* ---- P-* 头 ---- */
        if (p->strip_p_headers) {
            /* 先执行 P3/P4 统一的 privacy 多模式逻辑（topo_privacy_apply）。
             * privacy_mode != "none" 时按 RFC 3323 处理；等于 "none" 时走 legacy。
             * NSBC_PRIVACY_424 = critical 模式无法满足隐私 → 调用方应返回 424。*/
            int prc = topo_privacy_apply(msg, p);
            if (prc == NSBC_PRIVACY_424) {
                /* critical + 无法满足 → 立刻返回，让 b2b_on_rx 拦截并回 424 */
                return NSBC_PRIVACY_424;
            }
            /* privacy_mode=none 时 topo_privacy_apply 不剥 P-Preferred/P-Early-Media ——
             * 这里补剥。如果 privacy_mode 有值（id/user/critical），P-Preferred/P-Early-Media
             * 仍应整链剥（隐私语义不支持这些头）。*/
            static sip_hdr_type_t p_strip[] = {
                SIP_H_P_PREFERRED_IDENTITY, SIP_H_P_EARLY_MEDIA
            };
            topo_strip_headers(msg, p_strip,
                               sizeof(p_strip)/sizeof(p_strip[0]));
        }
    }
    return NSBC_OK;
}

/* ---- Egress：wire-format SIP buffer 行级剥离 ---- */

/* ---- Egress：wire-format SIP buffer 行级剥离 + URI host rewrite ---- */

/* P1-2：在一条 SIP 头 value 字符串里把所有 sip: URI 的 host 换成 edge_name。
 * 扫描 "sip:" / "SIP:" 前缀 → 跳过可选 userinfo（到 @）→ 提取 host（到 : 或 > 或 ; 或 ,）
 * 替换 host 为 edge_name。返回新分配的 malloc buffer（不含头名和 CRLF，只含 value），
 * 调用方 free。不匹配时返回 NULL。
 *
 * 例："<sip:alice@10.0.0.163:5060;transport=udp>"
 *     → "<sip:alice@sip.example.com:5060;transport=udp>" */
/* P0: 零 malloc —— 写调用者提供的 out buffer。
 * 返回 NSBC_OK + out 填好；NSBC_NOMEM 表示 out_cap 不够；NSBC_NOMATCH 表示无 rewrite。*/
static int topo_rewrite_uri_host_zc(const char *in_val, size_t in_len,
                                     const char *edge_name,
                                     char *out, size_t out_cap, size_t *out_len)
{
    if (!in_val || !edge_name || !out || out_cap == 0) return NSBC_INVAL;

    size_t edge_n = strlen(edge_name);
    size_t w = 0;
    size_t i = 0;
    int rewrote = 0;

    while (i < in_len) {
        size_t sip_start = i;
        int found = 0;
        while (sip_start + 4 <= in_len) {
            char a = (char)tolower((unsigned char)in_val[sip_start]);
            char b = (char)tolower((unsigned char)in_val[sip_start+1]);
            char c = (char)tolower((unsigned char)in_val[sip_start+2]);
            char d = (char)tolower((unsigned char)in_val[sip_start+3]);
            if (a == 's' && b == 'i' && c == 'p' && d == ':') { found = 1; break; }
            sip_start++;
        }
        if (!found) {
            if (w + (in_len - i) + 1 > out_cap) return NSBC_NOMEM;
            memcpy(out + w, in_val + i, in_len - i);
            w += in_len - i;
            break;
        }
        if (sip_start > i) {
            if (w + (sip_start - i) + 1 > out_cap) return NSBC_NOMEM;
            memcpy(out + w, in_val + i, sip_start - i);
            w += sip_start - i;
        }
        if (w + 4 + 1 > out_cap) return NSBC_NOMEM;
        memcpy(out + w, in_val + sip_start, 4);
        w += 4;
        size_t p = sip_start + 4;

        size_t user_end = p;
        while (user_end < in_len && in_val[user_end] != '@'
               && in_val[user_end] != ':' && in_val[user_end] != '>'
               && in_val[user_end] != ';' && in_val[user_end] != ',')
            user_end++;
        int has_userinfo = (user_end < in_len && in_val[user_end] == '@');
        if (has_userinfo) {
            if (w + (user_end - p + 1) + 1 > out_cap) return NSBC_NOMEM;
            memcpy(out + w, in_val + p, user_end - p + 1);
            w += user_end - p + 1;
            p = user_end + 1;
        }

        size_t host_start = p;
        while (p < in_len && in_val[p] != ':' && in_val[p] != '>'
               && in_val[p] != ';' && in_val[p] != ','
               && in_val[p] != '\r' && in_val[p] != '\n')
            p++;
        size_t host_end = p;
        size_t old_host_len = host_end - host_start;

        if (old_host_len == 0 || old_host_len > 253) {
            if (w + (host_end - sip_start) + 1 > out_cap) return NSBC_NOMEM;
            memcpy(out + w, in_val + sip_start, host_end - sip_start);
            w += host_end - sip_start;
            i = host_end;
            continue;
        }

        if (w + edge_n + 1 > out_cap) return NSBC_NOMEM;
        memcpy(out + w, edge_name, edge_n);
        w += edge_n;
        rewrote = 1;
        i = host_end;
    }

    if (!rewrote) return NSBC_NOMATCH;
    out[w] = 0;
    *out_len = w;
    return NSBC_OK;
}

/* 判定 SIP header 行的头名（lc 小写）是否是 rewrite_contact 目标（Contact/Record-Route）*/
static int topo_line_is_rewrite_target(const char *lc)
{
    if (!lc) return 0;
    if (!strncmp(lc, "contact", 7)) return 1;          /* Contact / m= 等 */
    if (!strncmp(lc, "record-route", 12)) return 1;
    return 0;
}

/* 取头值起始：line_content 跳过 "Name:" 后的空格 */
static size_t topo_colon_past_header_name(const char *line_content, size_t len,
                                           char *lc_out, size_t lc_sz)
{
    size_t colon = 0;
    while (colon < len && line_content[colon] != ':') colon++;
    if (colon >= len) return (size_t)-1;
    /* 小写化头名 */
    size_t lc_n = colon < lc_sz - 1 ? colon : lc_sz - 1;
    for (size_t i = 0; i < lc_n; ++i)
        lc_out[i] = (char)tolower((unsigned char)line_content[i]);
    lc_out[lc_n] = 0;
    /* 跳过 ": " 后的空格（可选 LWS）*/
    size_t val_start = colon + 1;
    while (val_start < len && (line_content[val_start] == ' ' || line_content[val_start] == '\t'))
        val_start++;
    return val_start;
}

/* 判断 SIP header 行是否属于被剥类型（line 纯内容：不含 CRLF）*/
static int topo_line_match_strip(const char *line, size_t len, const topo_pol_t *p,
                                  int is_request)
{
    /* 取头名（':' 前，忽略大小写 + compact）*/
    size_t hname_len = len;
    while (hname_len > 0 && (line[hname_len-1] == '\r' || line[hname_len-1] == '\n'))
        hname_len--;
    size_t colon = 0;
    while (colon < hname_len && line[colon] != ':') colon++;
    if (colon == hname_len) return 0;   /* 不是 header 行 */

    /* 规范化到小写，拷贝到小缓冲 */
    char lc[64];
    size_t lc_n = colon < sizeof(lc)-1 ? colon : sizeof(lc)-1;
    for (size_t i = 0; i < lc_n; ++i) lc[i] = (char)tolower((unsigned char)line[i]);
    lc[lc_n] = 0;

    /* 逐类匹配 */
    /* 不可信场景我们剥内部路由头 —— egress 永远是可信出口，nsbc 自己加的 Via/RR 不剥
     *（要让 B leg 能正确路由回来），所以 egress 主要剥 Server/UA/P-* 指纹 */

    /* Server/User-Agent/Organization — 总是剥（防产品/版本指纹泄露）*/
    if (p->strip_server_ua) {
        if (!strncmp(lc, "server", 6)) return 1;
        if (!strncmp(lc, "user-agent", 10)) return 1;
        if (!strncmp(lc, "organization", 11)) return 1;
    }
    /* P-Asserted/P-Preferred/P-Early-Media — 隐私保护（Privacy:id 语义）*/
    if (p->strip_p_headers) {
        if (!strncmp(lc, "p-asserted-identity", 20)) return 1;
        if (!strncmp(lc, "p-preferred-identity", 20)) return 1;
        if (!strncmp(lc, "p-early-media", 13)) return 1;
        if (!strncmp(lc, "p-associated-uri", 16)) return 1;
    }
    /* Record-Route — 如果 rewrite_contact 关闭，内部 RR 可能泄露 */
    if (p->strip_record_route && !strncmp(lc, "record-route", 12)) return 1;
    (void)is_request;
    return 0;
}

/* P0: 零 malloc —— 调用者提供 out 缓冲区（cap 至少 in_len+8），
 * 函数只做 memcpy + 判定 + 跳过，不 malloc/realloc/free 任何 buffer。
 * 返回：
 *   NSBC_OK      → out/out_len 填好，可能已改写
 *   NSBC_NOMATCH → out/out_len 未改（不需要剥/改写任何东西）
 *   NSBC_NOMEM   → out_cap 不够（调用者应给更大的 buffer，或降级）
 *   NSBC_INVAL   → 参数非法
 *
 * ★ 这是关键的热路径优化：sip_txn.c 的 t_send 首发调一次（out 是 txn 结构体里
 * 预分配的 arena 缓冲），重发直接用缓存，零 malloc/free。 */
int topo_egress_strip_raw(const char *in, size_t in_len,
                          char *out, size_t out_cap, size_t *out_len)
{
    if (!in || !out || !out_len || out_cap == 0) return NSBC_INVAL;
    const topo_pol_t *p = topo_policy_get();
    if (!any_mutation(p)) return NSBC_NOMATCH;

    size_t w = 0;
    size_t i = 0;
    int line_idx = 0;
    /* ★ P0-4 FIX: 记录 header 结束（首个空行之后）的位置，body 原样拷贝，
     * 不参与 strip / 尾部 CRLF 归一化，避免改写 Content-Length 所指的内容。 */
    size_t body_off = in_len;

    /* 临时小 buffer：Via NAT strip / rewrite_uri 结果写入 out 的内部位置，
     * 不需要 malloc —— 因为它们最终要 memcpy 进 out，直接写到 out 预留位置
     * 或用栈上小 buffer。栈上 512B 足够所有 Via/NAT rewrite 值（header value 不可能超过 512B）*/
    char tmp_val[512];
    size_t tmp_val_len = 0;

    while (i < in_len) {
        size_t eol = i;
        while (eol < in_len && in[eol] != '\n') eol++;

        size_t line_content_end = eol;
        while (line_content_end > i && in[line_content_end-1] == '\r')
            line_content_end--;
        size_t line_content_len = line_content_end - i;
        size_t total_line_len = (eol < in_len) ? (eol + 1 - i) : line_content_len;

        /* ★ P0-4 FIX: 空行 = header 结束。记录 body 起点并停止逐行处理，
         * 后面的 SDP 等内容整体 memcpy，绝不按 header 行剥/改。 */
        if (line_idx > 0 && line_content_len == 0) {
            body_off = (eol < in_len) ? eol + 1 : in_len;
            break;
        }

        char lc[64];
        size_t val_start = (size_t)-1;
        if (line_idx > 0 && line_content_len > 0)
            val_start = topo_colon_past_header_name(in + i, line_content_len,
                                                     lc, sizeof(lc));

        int did_via_nat = 0;
        int did_rewrite = 0;

        /* —— Via NAT param 精剥（零 malloc 版本）—— */
        if (line_idx > 0 && val_start != (size_t)-1
            && p->strip_via_branch
            && !topo_line_is_rewrite_target(lc)
            && !strncmp(lc, "via", 3)) {
            size_t colon_pos_via = 0;
            while (colon_pos_via < line_content_len
                   && in[i + colon_pos_via] != ':') colon_pos_via++;
            size_t hdr_part_len = colon_pos_via + 1;
            size_t val_len_via = line_content_end - (i + val_start);

            int rc = topo_strip_via_nat_params_zc(
                in + val_start, val_len_via,
                tmp_val, sizeof(tmp_val), &tmp_val_len);
            if (rc == NSBC_OK) {
                size_t crlf_len_via = (eol < in_len)
                    ? (total_line_len - line_content_len) : 0;
                if (w + hdr_part_len + 1 + tmp_val_len + crlf_len_via + 1 > out_cap) {
                    /* ★ P1-10 FIX: 单行 rewrite 后 cap 不够 → 原样拷贝该行（跳过改写），
                     * 继续其他 Via strip。绝不整体 return NOMEM 导致 t_send 降级透传。 */
                    static _Thread_local int p10_via = 0;
                    if ((p10_via++) % 100 == 0)
                        llog(LOG_WARN, "topo",
                             "P1-10: Via rewrite out_cap=%zu too small — fallback raw line (w=%zu)",
                             out_cap, w);
                    if (w + total_line_len + 1 > out_cap) return NSBC_NOMEM;
                    memcpy(out + w, in + i, total_line_len);
                    w += total_line_len;
                    did_via_nat = 1;  /* 标记已处理（虽未改写） */
                    goto next_line;
                }
                memcpy(out + w, in + i, hdr_part_len); w += hdr_part_len;
                out[w++] = ' ';
                memcpy(out + w, tmp_val, tmp_val_len); w += tmp_val_len;
                if (crlf_len_via > 0) {
                    memcpy(out + w, in + line_content_end, crlf_len_via);
                    w += crlf_len_via;
                }
                static _Thread_local int vn_count = 0;
                if ((vn_count++) < 3)
                    llog(LOG_DEBUG, "topo", "egress Via strip NAT params (zc)");
                did_via_nat = 1;
            }
        }

        /* —— Contact/Record-Route rewrite（零 malloc 版本）—— */
        if (!did_via_nat && val_start != (size_t)-1
            && p->rewrite_contact && p->edge_name[0]
            && topo_line_is_rewrite_target(lc)) {
            size_t colon_pos = 0;
            while (colon_pos < line_content_len
                   && in[i + colon_pos] != ':') colon_pos++;
            size_t hdr_part_len = colon_pos + 1;
            size_t val_len = line_content_end - (i + val_start);

            int rc = topo_rewrite_uri_host_zc(
                in + val_start, val_len, p->edge_name,
                tmp_val, sizeof(tmp_val), &tmp_val_len);
            if (rc == NSBC_OK) {
                size_t crlf_len = (eol < in_len) ? (total_line_len - line_content_len) : 0;
                if (w + hdr_part_len + 1 + tmp_val_len + crlf_len + 1 > out_cap) {
                    /* ★ P1-10 FIX: Contact rewrite cap 不够 → 原样拷贝该行，继续 Via strip */
                    static _Thread_local int p10_rw = 0;
                    if ((p10_rw++) % 100 == 0)
                        llog(LOG_WARN, "topo",
                             "P1-10: Contact rewrite out_cap too small — fallback raw line");
                    if (w + total_line_len + 1 > out_cap) return NSBC_NOMEM;
                    memcpy(out + w, in + i, total_line_len);
                    w += total_line_len;
                    did_rewrite = 1;
                    goto next_line;
                }
                memcpy(out + w, in + i, hdr_part_len); w += hdr_part_len;
                out[w++] = ' ';
                memcpy(out + w, tmp_val, tmp_val_len); w += tmp_val_len;
                if (crlf_len > 0) {
                    memcpy(out + w, in + line_content_end, crlf_len);
                    w += crlf_len;
                }
                static _Thread_local int rw_count = 0;
                if ((rw_count++) < 3)
                    llog(LOG_DEBUG, "topo", "egress rewrite %s → edge=%s (zc)",
                         lc, p->edge_name);
                did_rewrite = 1;
            }
        }

        /* —— strip 判定 —— */
        if (!did_via_nat && !did_rewrite) {
            int strip = 0;
            if (line_idx > 0 && val_start != (size_t)-1 && line_content_len > 0)
                strip = topo_line_match_strip(in + i, line_content_len, p, 0);

            if (!strip) {
                if (w + total_line_len + 1 > out_cap) return NSBC_NOMEM;
                memcpy(out + w, in + i, total_line_len);
                w += total_line_len;
            } else {
                static _Thread_local int strip_count = 0;
                if ((strip_count++) < 3)
                    llog(LOG_DEBUG, "topo", "egress strip hdr=%s first=%.*s",
                         lc,
                         (int)(line_content_len > 48 ? 48 : line_content_len),
                         in + i);
            }
        }

        next_line:;  /* ★ P1-10 FIX: 单行 rewrite 失败 fallback 跳到这里先推进游标再继续下一行 */
        i += total_line_len;
        line_idx++;
    }

    /* 尾部清理：只作用于 header 区（body 尚未写入） */
    while (w >= 2 && out[w-2] == '\r' && out[w-1] == '\n') w -= 2;
    while (w >= 1 && out[w-1] == '\n') w -= 1;
    if (w > 0 && !(w >= 4 && out[w-4] == '\r' && out[w-3] == '\n'
                   && out[w-2] == '\r' && out[w-1] == '\n')) {
        int need = 4 - (w >= 2 && out[w-2] == '\r' && out[w-1] == '\n' ? 2 : 0);
        if (w + need + 1 > out_cap) return NSBC_NOMEM;
        if (need == 2) { out[w++] = '\r'; out[w++] = '\n'; }
        else { out[w++] = '\r'; out[w++] = '\n'; out[w++] = '\r'; out[w++] = '\n'; }
    }
    /* ★ P0-4 FIX: body 原样拷贝（不 strip、不归一化 CRLF），保持 Content-Length 一致 */
    if (body_off < in_len) {
        size_t body_len = in_len - body_off;
        if (w + body_len + 1 > out_cap) return NSBC_NOMEM;
        memcpy(out + w, in + body_off, body_len);
        w += body_len;
    }
    out[w] = 0;
    *out_len = w;
    return NSBC_OK;
}

/* topo_egress / topo_user_agent 是头文件 topo_hide.h 导出的预留 API。
 * 当前 P0 阶段外部暂无调用（真正的 egress 处理在 wire-format 层
 * topo_egress_strip_raw 接线），加 __attribute__((unused)) 消除 -Werror。
 * 将来 b2b/sip_msg_t 级接线直接复用这些函数，删除 attribute 即可。*/
__attribute__((unused))
int topo_egress(sip_msg_t *msg, const topo_pol_t *p, int trusted)
{
    (void)trusted;
    /* sip_msg_t 级别的 egress 改写（Contact host rewrite / UA 替换 / Privacy 处理）。
     * 当前 P1+ 阶段真正的 egress 处理在 wire-format 层 topo_egress_strip_raw ——
     * 这个函数预留给 sip_msg_t 内部头结构同步改写（让 handle_new_invite 也能看到
     * 改写后的 Contact/RR host），将来接线。现在仅做 Server/UA 指纹剥除兜底。*/
    if (msg == NULL || p == NULL) return NSBC_INVAL;
    if (!any_mutation(p)) return NSBC_OK;
    if (p->strip_server_ua) {
        topo_strip_header(msg, SIP_H_SERVER);
        topo_strip_header(msg, SIP_H_USER_AGENT);
        topo_strip_header(msg, SIP_H_ORGANIZATION);
    }
    return NSBC_OK;
}

__attribute__((unused))
const char *topo_user_agent(const topo_pol_t *p)
{
    if (p && p->user_agent[0] != '\0')
        return p->user_agent;
    const topo_pol_t *rp = topo_policy_get();
    if (rp->user_agent[0] != '\0')
        return rp->user_agent;
    return TOPO_DEFAULT_UA;
}
