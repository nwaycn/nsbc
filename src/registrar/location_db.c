#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "location_db.h"
#include "sip_transport.h"
#include "log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOC_AOR_BUCKETS 64

typedef struct loc_node {
    struct loc_node *next;
    loc_binding_t b;
} loc_node_t;

typedef struct loc_aor {
    struct loc_aor *next;
    loc_node_t *bindings;
    int n;
    char key[LOC_AOR_MAX];
} loc_aor_t;

typedef struct {
    pthread_mutex_t lock;
    loc_aor_t *aors[LOC_AOR_BUCKETS];
    int n; /* 本分片绑定数 */
} loc_shard_t;

struct loc_db {
    loc_db_cfg_t cfg;
    mem_slab_t *slab;
    loc_shard_t sh[LOC_SHARDS];
};

static uint32_t hash_aor(const char *s)
{
    uint32_t h = 2166136261u;
    for (; *s; ++s)
        h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

static loc_aor_t **aor_bucket(loc_shard_t *s, uint32_t hash)
{
    return &s->aors[(hash >> 6) & (LOC_AOR_BUCKETS - 1)];
}

static loc_aor_t *aor_find(loc_aor_t *aor, const char *key)
{
    for (; aor; aor = aor->next)
        if (strcmp(aor->key, key) == 0)
            return aor;
    return NULL;
}

static void aor_unlink_empty(loc_aor_t **bucket, loc_aor_t *aor)
{
    if (aor->n != 0)
        return;
    while (*bucket && *bucket != aor)
        bucket = &(*bucket)->next;
    if (*bucket) {
        *bucket = aor->next;
        free(aor);
    }
}

int loc_db_create(const loc_db_cfg_t *cfg, loc_db_t **out)
{
    loc_db_t *db = calloc(1, sizeof(*db));
    if (!db)
        return NSBC_NOMEM;
    db->cfg = *cfg;
    if (db->cfg.capacity <= 0)
        db->cfg.capacity = 100000;
    if (db->cfg.max_contacts <= 0)
        db->cfg.max_contacts = 10;
    for (int i = 0; i < LOC_SHARDS; ++i)
        pthread_mutex_init(&db->sh[i].lock, NULL);

    mem_slab_cfg_t sc = {"loc_binding", sizeof(loc_node_t),
                         db->cfg.capacity, 16, db->cfg.arena, NULL, NULL};
    nsbc_rc_t rc = mem_slab_create(&sc, &db->slab);
    if (rc != NSBC_OK) {
        for (int i = 0; i < LOC_SHARDS; ++i)
            pthread_mutex_destroy(&db->sh[i].lock);
        free(db);
        return rc;
    }
    *out = db;
    return NSBC_OK;
}

void loc_db_destroy(loc_db_t *db)
{
    if (!db)
        return;
    for (int i = 0; i < LOC_SHARDS; ++i) {
        for (int b = 0; b < LOC_AOR_BUCKETS; ++b) {
            loc_aor_t *aor = db->sh[i].aors[b];
            while (aor) {
                loc_aor_t *next = aor->next;
                free(aor);
                aor = next;
            }
        }
        pthread_mutex_destroy(&db->sh[i].lock);
    }
    mem_slab_destroy(db->slab);
    free(db);
}

loc_rc_t loc_upsert(loc_db_t *db, const loc_binding_t *b, uint64_t now_ms)
{
    uint32_t hash = hash_aor(b->aor);
    uint32_t h = hash & (LOC_SHARDS - 1);
    loc_shard_t *s = &db->sh[h];
    pthread_mutex_lock(&s->lock);

    loc_aor_t **bucket = aor_bucket(s, hash);
    loc_aor_t *aor = aor_find(*bucket, b->aor);
    if (!aor) {
        aor = calloc(1, sizeof(*aor));
        if (!aor) {
            pthread_mutex_unlock(&s->lock);
            return LOC_FULL;
        }
        snprintf(aor->key, sizeof(aor->key), "%s", b->aor);
        aor->next = *bucket;
        *bucket = aor;
    }

    /* Clean only this AoR on the update path; full-table expiration stays in loc_sweep. */
    loc_node_t **pp = &aor->bindings;
    while (*pp) {
        loc_node_t *cur = *pp;
        if (cur->b.expire_ms <= now_ms) {
            *pp = cur->next;
            mem_obj_release(cur);
            --s->n;
            --aor->n;
            continue;
        }
        pp = &cur->next;
    }

    loc_node_t *match = NULL;
    loc_node_t *lru = NULL;  /* 同 AoR 中 expire 最早的（LRU victim） */
    for (loc_node_t *p = aor->bindings; p; p = p->next) {
        /* 同 Call-ID 属同一注册事务系列：
         * - CSeq 回退 → LOC_STALE_CSEQ（拒绝）
         * - CSeq 相同 → 幂等重传，覆盖
         * - CSeq 更大 → 同一终端刷新/重连，**必须覆盖旧 binding**
         *   否则 WebRTC 每次断线重连生成新的随机 contact，
         *   但 Call-ID 不变 → 不覆盖 → 累积多条 → 触发 max 上限。 */
        if (!strcmp(p->b.callid, b->callid) && p->b.callid[0]) {
            if (b->cseq < p->b.cseq) {
                aor_unlink_empty(bucket, aor);
                pthread_mutex_unlock(&s->lock);
                return LOC_STALE_CSEQ; /* 同 Call-ID CSeq 回退：拒绝 */
            }
            /* 同 Call-ID：不管 CSeq 相同还是递增，都覆盖（同一终端刷新） */
            match = p;
            break;
        }
        if (!strcmp(p->b.contact, b->contact) ||
            (b->instance[0] && p->b.instance[0] &&
             !strcmp(p->b.instance, b->instance)) ||
            /* instance 为空时的软判定（WS 重连最常见场景）：
             * UA 不带 +sip.instance 时，WS 断线重连会生成新 contact + 新 callid
             * → 以上三个条件全 miss。同 IP + 同 transport 基本锁定同一终端。 */
            (!b->instance[0] &&
             (b->transport_proto == SIP_TR_WS || b->transport_proto == SIP_TR_WSS) &&
             p->b.received_ip[0] && b->received_ip[0] &&
             !strcmp(p->b.received_ip, b->received_ip) &&
             p->b.transport_proto == b->transport_proto)) {
            match = p;
            break;
        }
        /* 跟踪 LRU：同 AoR 中 expire 最早的 */
        if (!lru || p->b.expire_ms < lru->b.expire_ms)
            lru = p;
    }
    if (match) {
        match->b = *b;
        pthread_mutex_unlock(&s->lock);
        return LOC_OK;
    }
    if (aor->n >= db->cfg.max_contacts) {
        /* ★ 不再 LOC_FULL 503——LRU evict 同 AoR 中最早过期的 */
        if (lru) {
            loc_node_t **pp2 = &aor->bindings;
            while (*pp2 && *pp2 != lru) pp2 = &(*pp2)->next;
            if (*pp2) {
                uint64_t evicted_expire = lru->b.expire_ms;
                /* P3-19：llog 同步格式化，直接传 lru->b.contact 即可，
                 * 省去 128B 的 snprintf 临时拷贝（日志必须在覆盖 lru->b 之前发）。 */
                llog(LOG_INFO, "loc",
                     "loc_upsert LRU-evict aor=%s contact=%s expire_ms=%lu now_ms=%lu",
                     b->aor, lru->b.contact, (unsigned long)evicted_expire,
                     (unsigned long)now_ms);
                *pp2 = lru->next;
                lru->b = *b;
                lru->next = aor->bindings;
                aor->bindings = lru;
                pthread_mutex_unlock(&s->lock);
                return LOC_OK;
            }
        } else {
            aor_unlink_empty(bucket, aor);
            pthread_mutex_unlock(&s->lock);
            return LOC_FULL;
        }
    }
    loc_node_t *n = mem_slab_alloc_direct(db->slab);
    if (!n) {
        aor_unlink_empty(bucket, aor);
        pthread_mutex_unlock(&s->lock);
        return LOC_FULL;
    }
    n->b = *b;
    n->next = aor->bindings;
    aor->bindings = n;
    ++aor->n;
    ++s->n;
    pthread_mutex_unlock(&s->lock);
    return LOC_OK;
}

/* 兼容旧版本把 ;expires 等参数一并存进 contact 的键：规范化 <URI> 键按 '>' 前缀匹配 */
static int loc_contact_key_match(const char *stored, const char *key)
{
    if (!stored || !key) return 0;
    if (strcmp(stored, key) == 0) return 1;
    if (stored[0] != '<' || key[0] != '<') return 0;
    const char *gt = strchr(stored, '>');
    if (!gt) return 0;
    size_t slen = (size_t)(gt - stored) + 1;
    return strncmp(stored, key, slen) == 0 && key[slen] == '\0';
}

int loc_remove(loc_db_t *db, const char *aor, const char *contact)
{
    if (!db || !aor) return 0;
    uint32_t hash = hash_aor(aor);
    uint32_t h = hash & (LOC_SHARDS - 1);
    loc_shard_t *s = &db->sh[h];
    int removed = 0;
    int all = !contact || !strcmp(contact, "*");
    pthread_mutex_lock(&s->lock);
    loc_aor_t **bucket = aor_bucket(s, hash);
    loc_aor_t *entry = aor_find(*bucket, aor);
    if (!entry) {
        pthread_mutex_unlock(&s->lock);
        return 0;
    }
    loc_node_t **pp = &entry->bindings;
    while (*pp) {
        loc_node_t *p = *pp;
        if (all || loc_contact_key_match(p->b.contact, contact)) {
            *pp = p->next;
            mem_obj_release(p);
            ++removed;
            --s->n;
            --entry->n;
            continue;
        }
        pp = &p->next;
    }
    aor_unlink_empty(bucket, entry);
    pthread_mutex_unlock(&s->lock);
    return removed;
}

void loc_db_clear_all(loc_db_t *db)
{
    if (!db) return;
    for (int si = 0; si < LOC_SHARDS; si++) {
        loc_shard_t *sh = &db->sh[si];
        pthread_mutex_lock(&sh->lock);
        for (int bi = 0; bi < LOC_AOR_BUCKETS; bi++) {
            loc_aor_t *aor = sh->aors[bi];
            sh->aors[bi] = NULL;
            while (aor) {
                loc_aor_t *anext = aor->next;
                loc_node_t *p = aor->bindings;
                aor->bindings = NULL;
                aor->n = 0;
                while (p) {
                    loc_node_t *pnext = p->next;
                    mem_obj_release(p);
                    p = pnext;
                }
                free(aor);
                aor = anext;
            }
        }
        sh->n = 0;
        pthread_mutex_unlock(&sh->lock);
    }
}

int loc_query(loc_db_t *db, const char *aor, loc_binding_t *out, int max,
              uint64_t now_ms)
{
    if (!db || !out || max <= 0) return 0;
    uint32_t hash = hash_aor(aor);
    uint32_t h = hash & (LOC_SHARDS - 1);
    loc_shard_t *s = &db->sh[h];
    int n = 0;
    pthread_mutex_lock(&s->lock);
    loc_aor_t *entry = aor_find(*aor_bucket(s, hash), aor);
    /* 扫描全部有效绑定选出 q 最大的前 max 条（而非只取链表前 max 条再排序） */
    for (loc_node_t *p = entry ? entry->bindings : NULL; p; p = p->next) {
        if (p->b.expire_ms <= now_ms) {
            /* 目标 AoR 找到但已过期——单次诊断 log */
            static int diag_exp_seen = 0;
            if (!diag_exp_seen++) {
                llog(LOG_WARN, "loc",
                     "loc_query expire-skip aor=%s expire_ms=%lu now_ms=%lu shard=%u",
                     aor, (unsigned long)p->b.expire_ms,
                     (unsigned long)now_ms, (unsigned)h);
            }
            continue;
        }
        if (n < max) {
            out[n++] = p->b;
        } else {
            int min_i = 0;
            for (int k = 1; k < max; ++k)
                if (out[k].q < out[min_i].q) min_i = k;
            if (p->b.q > out[min_i].q) out[min_i] = p->b;
        }
    }
    pthread_mutex_unlock(&s->lock);
    /* q 降序（插入排序，max 很小） */
    for (int i = 1; i < n; ++i) {
        loc_binding_t t = out[i];
        int j = i - 1;
        while (j >= 0 && out[j].q < t.q) {
            out[j + 1] = out[j];
            --j;
        }
        out[j + 1] = t;
    }
    return n;
}

int loc_sweep(loc_db_t *db, uint64_t now_ms, loc_expunge_cb cb, void *ud)
{
    int removed = 0;
    /* 每次调用仍完整扫描全部 shard × bucket（不跳桶、不跨 tick 续扫，过期延迟零增加）；
     * 但改为每处理一个 bucket 就释放一次分片锁，并在锁外 flush 该桶的 pending 回调/释放。
     * 游标只用整数桶号 b，绝不跨解锁保存 loc_aor_t*（防并发 loc_remove/loc_upsert
     * 释放空 AoR 导致 UAF 或漏扫同桶后续 AoR）。 */
    for (int i = 0; i < LOC_SHARDS; ++i) {
        loc_shard_t *s = &db->sh[i];
        for (int b = 0; b < LOC_AOR_BUCKETS; ++b) {
            loc_node_t *pending = NULL;   /* 已摘链、待锁外回调/释放 */
            pthread_mutex_lock(&s->lock);
            loc_aor_t **ap = &s->aors[b];
            while (*ap) {
                loc_aor_t *aor = *ap;
                loc_node_t **pp = &aor->bindings;
                while (*pp) {
                    loc_node_t *p = *pp;
                    if (p->b.expire_ms <= now_ms) {
                        *pp = p->next;
                        /* ★ P1：不在分片锁内回调上层（可能触发 Rust DELETE/IO，
                         * 长时间持锁阻塞同分片注册）。先挂到 pending，锁外处理。 */
                        p->next = pending;
                        pending = p;
                        ++removed;
                        --s->n;
                        --aor->n;
                        continue;
                    }
                    pp = &p->next;
                }
                if (aor->n == 0) {
                    *ap = aor->next;
                    free(aor);
                } else {
                    ap = &aor->next;
                }
            }
            pthread_mutex_unlock(&s->lock);
            while (pending) {
                loc_node_t *q = pending;
                pending = q->next;
                if (cb) cb(&q->b, ud);
                mem_obj_release(q);
            }
        }
    }
    return removed;
}

uint64_t loc_db_count(loc_db_t *db)
{
    uint64_t n = 0;
    for (int i = 0; i < LOC_SHARDS; ++i) {
        pthread_mutex_lock(&db->sh[i].lock);
        n += (uint64_t)db->sh[i].n;
        pthread_mutex_unlock(&db->sh[i].lock);
    }
    return n;
}

/* 遍历所有有效（未过期）绑定，回调 cb 收到 b 的副本 + now_ms。
 * cb 返回非 0 时停止遍历（截断）。过期条目跳过（与 loc_query 同口径）。 */
int loc_db_foreach(loc_db_t *db, uint64_t now_ms,
                   int (*cb)(const loc_binding_t *b, void *ud), void *ud)
{
    int shown = 0;
    for (int i = 0; i < LOC_SHARDS; ++i) {
        pthread_mutex_lock(&db->sh[i].lock);
        for (int b = 0; b < LOC_AOR_BUCKETS; ++b) {
            for (loc_aor_t *aor = db->sh[i].aors[b]; aor; aor = aor->next) {
                for (loc_node_t *p = aor->bindings; p; p = p->next) {
                    int expired = (p->b.expire_ms <= now_ms);
                    if (!expired) {
                        int rc = cb(&p->b, ud);
                        ++shown;
                        if (rc != 0) {
                            pthread_mutex_unlock(&db->sh[i].lock);
                            return shown;
                        }
                    }
                }
            }
        }
        pthread_mutex_unlock(&db->sh[i].lock);
    }
    return shown;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
