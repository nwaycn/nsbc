#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "sip_dialog.h"
#include "log.h"
#include "nsbc_hash.h"
#include "nsbc_id.h"
#include "nsbc_list.h"

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define DLG_SHARDS 1024   /* 64 → 1024: find_obj 链表扫描从 ~780→~49 dialog，延迟降 16 倍 */

typedef struct {
    pthread_mutex_t lock;
    nsbc_hnode_t *head;
} dlg_shard_t;

struct dlg_mgr {
    dlg_mgr_cfg_t cfg;
    mem_slab_t *slab_own;
    dlg_shard_t sh[DLG_SHARDS];
    unsigned long active;
};

typedef struct dlg_obj {
    nsbc_hnode_t link;
    sip_dialog_t d;
    /* ★ P1-36 FIX: 原子引用计数。dlg_find 在锁内 +1，调用方用完 dlg_unref；
     * dlg_close 只摘链置 CLOSED，不立即 obj_destroy——等归零。
     * 防止 call_destroy 调 dlg_close → obj_destroy → 中间 dlg_find 调用方
     * 继续用裸指针写 remote_tag/target → UAF。 */
    uint32_t refcnt;
} dlg_obj_t;

static void tok_copy(char *dst, size_t cap, sip_tok_t t)
{
    size_t n = t.len < cap - 1 ? t.len : cap - 1;
    memcpy(dst, t.p, n);
    dst[n] = '\0';
}

/* ★ P1 修复：remote target 必须是完整 Contact URI（RFC 3261 §12.1.1），
 * 之前只存 uri.host，后续 BYE/ACK/INFO 的 R-URI 丢失 user/port/transport 参数。
 * 直接从 Contact 头值取 URI 部分（name-addr 取 <> 内），原样保留所有参数。 */
static void dlg_copy_contact_uri(char *out, size_t cap, const sip_hdr_t *h)
{
    if (!out || cap == 0)
        return;
    out[0] = '\0';
    if (!h || !h->value.p || h->value.len == 0)
        return;
    const char *p = h->value.p;
    size_t len = h->value.len;
    const char *lt = memchr(p, '<', len);
    if (lt) {
        const char *gt = memchr(lt + 1, '>', len - (size_t)(lt + 1 - p));
        if (gt) {
            p = lt + 1;
            len = (size_t)(gt - p);
        }
    } else {
        while (len && (*p == ' ' || *p == '\t')) { ++p; --len; }
        while (len && (p[len - 1] == ' ' || p[len - 1] == '\t')) --len;
    }
    if (len >= cap)
        len = cap - 1;
    memcpy(out, p, len);
    out[len] = '\0';
}

static dlg_shard_t *shard(dlg_mgr_t *m, const char *cid, size_t clen,
                          const char *lt, size_t ltlen)
{
    uint64_t h = nsbc_hash2(cid, clen, lt, ltlen);
    return &m->sh[nsbc_hash_shard(h, DLG_SHARDS)];
}

int dlg_mgr_create(const dlg_mgr_cfg_t *cfg, dlg_mgr_t **out)
{
    dlg_mgr_t *m = calloc(1, sizeof(*m));
    if (!m)
        return NSBC_NOMEM;
    m->cfg = *cfg;
    for (int i = 0; i < DLG_SHARDS; ++i)
        pthread_mutex_init(&m->sh[i].lock, NULL);
    if (!m->cfg.slab) {
        mem_slab_cfg_t sc = {"sip_dialog", sizeof(dlg_obj_t),
                            cfg->capacity > 0 ? cfg->capacity : 50000, 8,
                            cfg->arena, NULL, NULL};
        if (mem_slab_create(&sc, &m->slab_own) != NSBC_OK) {
            free(m);
            return NSBC_NOMEM;
        }
        m->cfg.slab = m->slab_own;
    }
    *out = m;
    return NSBC_OK;
}

void dlg_mgr_destroy(dlg_mgr_t *m)
{
    for (int i = 0; i < DLG_SHARDS; ++i) {
        nsbc_hnode_t *h = m->sh[i].head;
        while (h) {
            dlg_obj_t *o = NSBC_CONTAINER_OF(h, dlg_obj_t, link);
            h = h->next;
            /* ★ P1-36: 销毁前做 refcnt 归零断言。
             * 进程退出时所有 dlg_close 应该已经走完 —— 如果还有 refcnt>1
             * 说明某处 dlg_close 漏调或 find_obj 的 ref 没释放。不阻断销毁，
             * 但在日志里留下警告便于线上排查。 */
            uint32_t rc = __atomic_load_n(&o->refcnt, __ATOMIC_ACQUIRE);
            if (rc != 1) {
                llog(LOG_WARN, "dlg",
                    "dlg_mgr_destroy: dlg_obj refcnt=%u (expect 1, leak)", rc);
            }
            mem_obj_release(o);
        }
        pthread_mutex_destroy(&m->sh[i].lock);
    }
    if (m->slab_own)
        mem_slab_destroy(m->slab_own);
    free(m);
}

static dlg_obj_t *obj_new(dlg_mgr_t *m)
{
    dlg_obj_t *o = mem_slab_alloc_direct(m->cfg.slab);
    if (!o)
        return NULL;
    memset(o, 0, sizeof(*o));
    nsbc_hnode_init(&o->link);
    /* ★ P1-36: 创建者持有初始 ref（=1），dlg_close 时先摘链再 unref 归零 */
    o->refcnt = 1;
    __atomic_add_fetch(&m->active, 1, __ATOMIC_RELAXED);
    return o;
}

/* ★ P1-36: unref —— 归零才真正归还 slab。dlg_find 取 ref、dlg_close 放 ref。 */
static void obj_unref(dlg_mgr_t *m, dlg_obj_t *o)
{
    if (!o) return;
    uint32_t prev = __atomic_sub_fetch(&o->refcnt, 1, __ATOMIC_ACQ_REL);
    if (prev == 0) {
        __atomic_sub_fetch(&m->active, 1, __ATOMIC_RELAXED);
        mem_obj_release(o);
    }
}

/* ★ P1-36: ref —— dlg_find 在锁内给调用方增加引用 */
static void obj_ref(dlg_obj_t *o)
{
    if (!o) return;
    __atomic_add_fetch(&o->refcnt, 1, __ATOMIC_RELAXED);
}

sip_dialog_t *dlg_uas_new(dlg_mgr_t *m, const sip_msg_t *req)
{
    sip_hdr_t *cid = sip_hdr_get(req, SIP_H_CALL_ID);
    sip_hdr_t *from = sip_hdr_get(req, SIP_H_FROM);
    sip_hdr_t *contact = sip_hdr_get(req, SIP_H_CONTACT);
    sip_hdr_t *cseq = sip_hdr_get(req, SIP_H_CSEQ);
    /* ★ P0: cseq 空指针解引用崩溃 — 之前直接 parse_cseq(cseq) 没判 NULL */
    if (!m || !cid || !from || !cseq)
        return NULL;
    /* ★ P0: callid 长度检查 — 与 dlg_uac_new 保持一致，
     *   超长 Call-ID 会静默截断后 find_obj 里 memcmp 不会误匹配但行为不一致 */
    if (cid->value.len >= DLG_CALLID_MAX)
        return NULL;
    /* 必须先 parse_addr 再读 union 内的 tag 字段，避免读到未初始化成员 */
    if (sip_hdr_parse_addr(from) != NSBC_OK ||
        sip_hdr_parse_cseq(cseq) != NSBC_OK)
        return NULL;
    if (from->u.addr.tag.len >= DLG_TAG_MAX)
        return NULL;

    dlg_obj_t *o = obj_new(m);
    if (!o)
        return NULL;
    sip_dialog_t *d = &o->d;
    tok_copy(d->callid, sizeof(d->callid), cid->value);
    nsbc_rand_token(d->local_tag, DLG_TAG_MAX, 8);
    tok_copy(d->remote_tag, sizeof(d->remote_tag), from->u.addr.tag);
    d->dir = DLG_UAS;
    d->state = DLG_EARLY;
    d->remote_cseq = cseq->u.cseq.number;
    d->init_method = req->method;
    if (contact && sip_hdr_parse_addr(contact) == NSBC_OK)
        dlg_copy_contact_uri(d->target, sizeof(d->target), contact);
    /* UAS 路由集（dialog route set）：
     * RFC 3261 §12.2.1：dialog 内后续请求的 Route 头链由入站请求的
     * Record-Route 头顺序生成。但 INVITE 入站时 UE 可能从 REGISTER 200 OK
     * 的 Service-Route 拷贝了 Route 头（RFC 3608 §6.1）——如果请求没有
     * Record-Route，dialog route set 就必须从 Route 头来。
     *
     * 顺序：先 Record-Route（权威），再 Route（UE 提供，补全）。
     *
     * 值处理：不剥壳原始头值，保留 `;lr` / `transport=tcp` 等参数——
     * sip_hdr_parse_route 只解析 URI 部分丢弃参数，我们直接拷头 value
     * （形如 "<sip:p-cscf;lr>" 或 "sip:host"），后续 route_block 拼
     * "Route: <value>\r\n" 时能正确携带所有参数。 */
    int n = 0;
    for (sip_hdr_t *rr = sip_hdr_get(req, SIP_H_RECORD_ROUTE);
         rr && n < DLG_ROUTE_MAX; rr = sip_hdr_next(req, rr)) {
        if (rr->value.p && rr->value.len > 0) {
            /* 保留完整头值（含 ;lr 等参数） */
            snprintf(d->routes[n], sizeof(d->routes[n]), "%.*s",
                     (int)rr->value.len, rr->value.p);
            ++n;
        }
    }
    /* ★ B2BUA proxy 模式下，**绝对不能**从入站 INVITE 的 Route 头构造 dialog route set。
     *
     * RFC 3261 §12.2.1 说"dialog route set = 请求的 Record-Route 顺序"。当请求无 Record-Route 时，
     * UAC 带的 Route 头是它从 REGISTER Service-Route 拷来的（RFC 3608 §6.1）—— 这是 UA 自己的
     * outbound proxy 链，不是 B2BUA proxy 应该继承的路由。B2BUA 自己决定怎么路由到下一跳。
     *
     * 典型踩坑：MicroSIP 配了 OpenSIPS (10.0.0.80) 做 outbound → INVITE 带 Route: <sip:10.0.0.80;lr>
     * → 旧代码 fallback 拷进 dialog.routes → leg[0].routes 也带黑洞 → send_bye_leg 拼 BYE 时
     *   route_block() 把 Route 头带进去 → MicroSIP 沿 Route 走 10.0.0.80 → 黑洞挂断。
     *
     * 只有 Record-Route 是权威代理链（proxy 显式记录的），Route 头是 UA 的配置，B2BUA 不继承。
     */
    d->nroutes = n;

    dlg_shard_t *s = shard(m, d->callid, strlen(d->callid), d->local_tag,
                           strlen(d->local_tag));
    pthread_mutex_lock(&s->lock);
    o->link.next = s->head;
    s->head = &o->link;
    pthread_mutex_unlock(&s->lock);
    return d;
}

sip_dialog_t *dlg_uac_new(dlg_mgr_t *m, const char *callid, size_t clen,
                          const char *local_tag, size_t ltlen,
                          const char *contact_target, long cseq,
                          sip_method_t init_method)
{
    if (clen >= DLG_CALLID_MAX || ltlen >= DLG_TAG_MAX)
        return NULL;
    dlg_obj_t *o = obj_new(m);
    if (!o)
        return NULL;
    sip_dialog_t *d = &o->d;
    memcpy(d->callid, callid, clen);
    d->callid[clen] = '\0';
    memcpy(d->local_tag, local_tag, ltlen);
    d->local_tag[ltlen] = '\0';
    if (contact_target)
        snprintf(d->target, sizeof(d->target), "%s", contact_target);
    d->dir = DLG_UAC;
    d->state = DLG_EARLY;
    d->local_cseq = cseq;
    d->init_method = init_method;

    dlg_shard_t *s = shard(m, d->callid, strlen(d->callid), d->local_tag,
                           strlen(d->local_tag));
    pthread_mutex_lock(&s->lock);
    o->link.next = s->head;
    s->head = &o->link;
    pthread_mutex_unlock(&s->lock);
    return d;
}

static dlg_obj_t *find_obj(dlg_mgr_t *m, const char *cid, size_t clen,
                           const char *lt, size_t ltlen,
                           const char *rt, size_t rtlen)
{
    dlg_shard_t *s = shard(m, cid, clen, lt, ltlen);
    pthread_mutex_lock(&s->lock);
    for (nsbc_hnode_t *h = s->head; h; h = h->next) {
        dlg_obj_t *o = NSBC_CONTAINER_OF(h, dlg_obj_t, link);
        sip_dialog_t *d = &o->d;
        /* ★ P1: 热点路径去掉每节点 strlen — 直接用调用方传入长度 memcmp
         *   （memcmp 比 strlen+memcmp 快；调用方是 find_obj/dlg_match_msg
         *   都是已知精确 len，且 DLG_CALLID_MAX/DLG_TAG_MAX 都是定长 buffer） */
        if (!memcmp(d->callid, cid, clen) && d->callid[clen] == '\0' &&
            !memcmp(d->local_tag, lt, ltlen) && d->local_tag[ltlen] == '\0' &&
            (rtlen == 0 || (!memcmp(d->remote_tag, rt, rtlen) && d->remote_tag[rtlen] == '\0'))) {
            /* ★ P1-36 FIX: 锁内 obj_ref，解锁后调用方安全持有。
             * dlg_uac_on_response 锁外写 remote_tag/target/routes，
             * 之前 find_obj 已经 unlock → UAF 窗口。refcnt 保证对象存活。 */
            obj_ref(o);
            pthread_mutex_unlock(&s->lock);
            return o;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

/* EARLY UAC 的 remote_tag 尚空：无 rt 条件匹配唯一同 callid+lt */
static dlg_obj_t *find_uac_early(dlg_mgr_t *m, const char *cid, size_t clen,
                                 const char *lt, size_t ltlen)
{
    dlg_shard_t *s = shard(m, cid, clen, lt, ltlen);
    pthread_mutex_lock(&s->lock);
    for (nsbc_hnode_t *h = s->head; h; h = h->next) {
        dlg_obj_t *o = NSBC_CONTAINER_OF(h, dlg_obj_t, link);
        sip_dialog_t *d = &o->d;
        /* ★ P1: 同样去掉 strlen */
        if (d->dir == DLG_UAC &&
            !memcmp(d->callid, cid, clen) && d->callid[clen] == '\0' &&
            !memcmp(d->local_tag, lt, ltlen) && d->local_tag[ltlen] == '\0' &&
            d->remote_tag[0] == '\0') {
            /* ★ P1-36: 锁内 obj_ref（同 find_obj 修复） */
            obj_ref(o);
            pthread_mutex_unlock(&s->lock);
            return o;
        }
    }
    pthread_mutex_unlock(&s->lock);
    return NULL;
}

sip_dialog_t *dlg_find(dlg_mgr_t *m, const char *callid, size_t clen,
                       const char *local_tag, size_t ltlen,
                       const char *remote_tag, size_t rtlen)
{
    /* ★ P1-36 FIX: find_obj 锁内已 obj_ref，调用方直接拿到安全引用。
     * 之前 find_obj unlock 后 dlg_find 再裸返回 → 调用方写 remote_tag/target 时
     * dlg_close 可能已 obj_destroy → UAF。refcnt 保证调用方持有期间对象存活。 */
    dlg_obj_t *o = find_obj(m, callid, clen, local_tag, ltlen, remote_tag,
                            rtlen);
    /* ★ 注意：find_obj 已 obj_ref —— 这里不再重复 ref（之前改多了一次） */
    return o ? &o->d : NULL;
}

/* ★ P1-36: 调用方用完 dlg_find/dlg_from_msg/dlg_uac_on_response 返回的
 * sip_dialog_t* 后必须调此函数释放引用；dlg_close 内部也会 unref 一次。 */
void dlg_unref(dlg_mgr_t *m, sip_dialog_t *dp)
{
    if (!dp || !m) return;
    dlg_obj_t *o = NSBC_CONTAINER_OF(dp, dlg_obj_t, d);
    obj_unref(m, o);
}

int dlg_uac_on_response(dlg_mgr_t *m, const sip_msg_t *resp)
{
    sip_hdr_t *cid = sip_hdr_get(resp, SIP_H_CALL_ID);
    sip_hdr_t *to = sip_hdr_get(resp, SIP_H_TO);
    if (!cid || !to || sip_hdr_parse_addr(to) != NSBC_OK)
        return NSBC_PROTO;
    sip_tok_t ltt; /* UAC：local tag 在 From */
    sip_hdr_t *from = sip_hdr_get(resp, SIP_H_FROM);
    if (!from || sip_hdr_parse_addr(from) != NSBC_OK)
        return NSBC_PROTO;
    ltt = from->u.addr.tag;

    dlg_obj_t *o;
    if (to->u.addr.tag.p)
        o = find_obj(m, cid->value.p, cid->value.len, ltt.p, ltt.len,
                     to->u.addr.tag.p, to->u.addr.tag.len);
    else
        o = find_uac_early(m, cid->value.p, cid->value.len, ltt.p, ltt.len);
    if (!o)
        return NSBC_NOENT;
    sip_dialog_t *d = &o->d;
    if (to->u.addr.tag.p && d->remote_tag[0] == '\0')
        tok_copy(d->remote_tag, sizeof(d->remote_tag), to->u.addr.tag);
    sip_hdr_t *contact = sip_hdr_get(resp, SIP_H_CONTACT);
    if (contact && sip_hdr_parse_addr(contact) == NSBC_OK)
        dlg_copy_contact_uri(d->target, sizeof(d->target), contact);
    /* UAC 路由集 = Record-Route 逆序：直接从后往前填 d->routes，
     * 省掉 tmp[DLG_ROUTE_MAX][DLG_URI_MAX] 768B 栈空间。
     * ★ 关键：和 UAS (dlg_uas_new L148-149) 保持一致，直接存完整头值
     * （含 ;lr / transport 等参数，通常形如 "<sip:p-cscf;lr>"），
     * 不走 sip_hdr_parse_route 的 host-only 提取。b2bua route_block
     * 会通过首字符 '<' 智能判断是否需要补尖括号。 */
    const char *rr_p[DLG_ROUTE_MAX];
    size_t rr_len[DLG_ROUTE_MAX];
    int n = 0;
    for (sip_hdr_t *rr = sip_hdr_get(resp, SIP_H_RECORD_ROUTE);
         rr && n < DLG_ROUTE_MAX; rr = sip_hdr_next(resp, rr)) {
        if (rr->value.p && rr->value.len > 0) {
            rr_p[n] = rr->value.p;
            rr_len[n] = rr->value.len;
            ++n;
        }
    }
    /* UAC route set = Record-Route 逆序（RFC 3261 §12.1.1）写入 routes[0..n-1]，
     * 先清零避免压缩残留旧路由，保证 NUL 终止且不越界 */
    memset(d->routes, 0, sizeof(d->routes));
    for (int i = 0; i < n; ++i) {
        int idx = n - 1 - i;
        snprintf(d->routes[i], sizeof(d->routes[i]), "%.*s",
                 (int)rr_len[idx], rr_p[idx]);
    }
    d->nroutes = n;
    if (resp->status >= 200 && resp->status < 300)
        d->state = DLG_CONFIRMED;
    /* find_obj/find_uac_early 已释放分片锁（各自 unlock）；状态写入与
     * worker 哈希路由一致（同 Call-ID 同 worker），无并发写者。
     * ★ P1-36 FIX: find_obj/find_uac_early 已 obj_ref，用完必须 obj_unref。 */
    obj_unref(m, o);
    return NSBC_OK;
}

int dlg_uas_on_request(sip_dialog_t *d, const sip_msg_t *req)
{
    sip_hdr_t *cs = sip_hdr_get(req, SIP_H_CSEQ);
    if (!cs || sip_hdr_parse_cseq(cs) != NSBC_OK)
        return NSBC_PROTO;
    if (cs->u.cseq.number < d->remote_cseq)
        return NSBC_PROTO; /* 旧 CSeq：调用方回 500/忽略 */
    d->remote_cseq = cs->u.cseq.number;
    sip_hdr_t *contact = sip_hdr_get(req, SIP_H_CONTACT);
    if (contact && sip_hdr_parse_addr(contact) == NSBC_OK)
        dlg_copy_contact_uri(d->target, sizeof(d->target), contact);
    return NSBC_OK;
}

sip_dialog_t *dlg_match_msg(dlg_mgr_t *m, const sip_msg_t *msg,
                            dlg_dir_t dir)
{
    sip_hdr_t *cid = sip_hdr_get(msg, SIP_H_CALL_ID);
    sip_hdr_t *from = sip_hdr_get(msg, SIP_H_FROM);
    sip_hdr_t *to = sip_hdr_get(msg, SIP_H_TO);
    if (!cid || !from || !to)
        return NULL;
    if (sip_hdr_parse_addr(from) != NSBC_OK ||
        sip_hdr_parse_addr(to) != NSBC_OK)
        return NULL;
    if (dir == DLG_UAS) {
        /* 本机是 UAS：local tag 在 To */
        return dlg_find(m, cid->value.p, cid->value.len,
                        to->u.addr.tag.p, to->u.addr.tag.len,
                        from->u.addr.tag.p, from->u.addr.tag.len);
    }
    return dlg_find(m, cid->value.p, cid->value.len,
                    from->u.addr.tag.p, from->u.addr.tag.len,
                    to->u.addr.tag.p, to->u.addr.tag.len);
}

void dlg_close(dlg_mgr_t *m, sip_dialog_t *dp)
{
    /* 通过 container_of 反查对象：dp 是 dlg_obj_t 首成员后的字段，
     * 直接用偏移定位 */
    dlg_obj_t *o = NSBC_CONTAINER_OF(dp, dlg_obj_t, d);
    sip_dialog_t *d = dp;
    dlg_shard_t *s = shard(m, d->callid, strlen(d->callid), d->local_tag,
                           strlen(d->local_tag));
    pthread_mutex_lock(&s->lock);
    for (nsbc_hnode_t **pp = &s->head; *pp; pp = &(*pp)->next) {
        if (*pp == &o->link) {
            /* ★ P1-36 FIX: 只摘链置 CLOSED，不立即 obj_destroy。
             * 之前 obj_destroy 立即归还 slab → 新呼叫可能复用槽位 →
             * 中间 dlg_find 调用方继续写 → UAF / 跨呼叫串写。
             * 摘链后 refcnt 归零才 obj_destroy（dlg_unref 或 dlg_close 自己）。 */
            *pp = o->link.next;
            d->state = DLG_CLOSED;
            pthread_mutex_unlock(&s->lock);
            /* 放掉 close 自身持有的 ref（= obj_new 的初始 ref）；
             * dlg_find 拿的 ref 由调用方 dlg_unref 释放，归零才真正归还。 */
            obj_unref(m, o);
            return;
        }
    }
    pthread_mutex_unlock(&s->lock);
}

uint64_t dlg_mgr_active(dlg_mgr_t *m)
{
    return __atomic_load_n(&m->active, __ATOMIC_RELAXED);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
