#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "timer_wheel.h"

#include <pthread.h>
#include <stdlib.h>

#define TW_N0 (1u << TW_L0_BITS)
#define TW_N1 (1u << TW_LN_BITS)
#define TW_N2 (1u << TW_LN_BITS)
#define TW_M0 (TW_N0 - 1u)
#define TW_M1 (TW_N1 - 1u)
#define TW_M2 (TW_N2 - 1u)

static uint64_t tw_ticks(const tw_t *w, uint64_t ms)
{
    return ms / w->tick_ms;
}

int tw_init(tw_t *w, uint64_t tick_ms, uint64_t now_ms)
{
    if (tick_ms == 0)
        return NSBC_INVAL;
    w->tick_ms = tick_ms;
    w->now_ms = now_ms;
    pthread_mutex_init(&w->lock, NULL);
    const uint32_t n[TW_LEVELS] = {TW_N0, TW_N1, TW_N2};
    for (int l = 0; l < TW_LEVELS; ++l) {
        w->lv[l].nslots = n[l];
        w->lv[l].cur = 0;
        w->lv[l].slots = calloc(n[l], sizeof(nsbc_node_t));
        if (!w->lv[l].slots) {
            for (int k = 0; k < l; ++k)
                free(w->lv[k].slots);
            pthread_mutex_destroy(&w->lock);
            return NSBC_NOMEM;
        }
        for (uint32_t i = 0; i < n[l]; ++i)
            nsbc_node_init(&w->lv[l].slots[i]);
    }
    return NSBC_OK;
}

void tw_fini(tw_t *w)
{
    for (int l = 0; l < TW_LEVELS; ++l)
        free(w->lv[l].slots);
    pthread_mutex_destroy(&w->lock);
}

void tw_node_init(tw_node_t *n)
{
    nsbc_node_init(&n->link);
    n->expire_ms = 0;
    n->cb = NULL;
    n->arg = NULL;
    n->rotation = 0;
    n->level = 0;
    n->queued = 0;
    n->cancelled = 0;
}

/* 按绝对到期 tick 挂槽；调用时 node 已不在任何槽中（调用方持锁）。
 * round_cur=1（新增/续约路径）：到期 tick 落在当前 tick 桶内时挂入
 * 下一槽——当前槽在本次推进开始时已过，下一槽在跨 tick 边界时排空；
 * round_cur=0（级联/重挂路径）：按精确 et 挂槽。 */
static void tw_enqueue(tw_t *w, tw_node_t *n, uint64_t now_tick,
                       int round_cur)
{
    uint64_t et = tw_ticks(w, n->expire_ms);
    uint64_t d = (et > now_tick) ? et - now_tick : 1;
    uint64_t s0tick = (round_cur && et <= now_tick) ? now_tick + 1 : et;
    nsbc_node_t *slot;
    if (d < TW_N0) {
        n->level = 0;
        slot = &w->lv[0].slots[(uint32_t)s0tick & TW_M0];
    } else if (d < (uint64_t)TW_N0 * TW_N1) {
        n->level = 1;
        slot = &w->lv[1].slots[(uint32_t)(et >> TW_L0_BITS) & TW_M1];
    } else {
        n->level = 2;
        slot = &w->lv[2].slots[(uint32_t)(et >> (TW_L0_BITS + TW_LN_BITS)) &
                               TW_M2];
    }
    n->queued = 1;
    nsbc_list_insert(slot, &n->link);
}

int tw_add(tw_t *w, tw_node_t *n, uint64_t expire_ms, tw_cb_fn cb,
           void *arg)
{
    pthread_mutex_lock(&w->lock);
    if (!n || !cb || expire_ms <= w->now_ms || n->queued) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_INVAL;
    }
    uint64_t d_ticks = (expire_ms - w->now_ms + w->tick_ms - 1) / w->tick_ms;
    if (d_ticks >= (uint64_t)TW_N0 * TW_N1 * TW_N2) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_INVAL; /* 超出 L2 跨度：调用方自行分段重挂 */
    }
    n->expire_ms = expire_ms;
    n->cb = cb;
    n->arg = arg;
    n->cancelled = 0;
    tw_enqueue(w, n, tw_ticks(w, w->now_ms), 1);
    pthread_mutex_unlock(&w->lock);
    return NSBC_OK;
}

int tw_del(tw_t *w, tw_node_t *n)
{
    pthread_mutex_lock(&w->lock);
    if (!n || !n->queued) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }
    nsbc_list_del(&n->link);
    n->queued = 0;
    pthread_mutex_unlock(&w->lock);
    return 1;
}

int tw_mod(tw_t *w, tw_node_t *n, uint64_t expire_ms)
{
    pthread_mutex_lock(&w->lock);
    if (!n || !n->queued || !n->cb || expire_ms <= w->now_ms) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_INVAL;
    }
    uint64_t d_ticks = (expire_ms - w->now_ms + w->tick_ms - 1) / w->tick_ms;
    if (d_ticks >= (uint64_t)TW_N0 * TW_N1 * TW_N2) {
        /* 参数非法时不摘旧节点，避免 tw_mod 返回失败后原定时器被静默丢失 */
        pthread_mutex_unlock(&w->lock);
        return NSBC_INVAL;
    }
    nsbc_list_del(&n->link);
    n->queued = 0;
    n->expire_ms = expire_ms;
    n->cancelled = 0;
    tw_enqueue(w, n, tw_ticks(w, w->now_ms), 1);
    pthread_mutex_unlock(&w->lock);
    return NSBC_OK;
}

/* 摘出某 slot 中到期节点到 fired 链；未到期保持原位（它们已在正确槽位，
 * 下次 advance 自然会扫到 —— 不做 re-enqueue 避免 catch-up 风暴）。持锁调用 */
static void tw_collect_fired(tw_t *w, nsbc_node_t *slot, uint64_t now_tick,
                             nsbc_node_t *fired)
{
    nsbc_node_t *pos, *tmp;
    nsbc_list_for_each_safe(pos, tmp, slot)
    {
        tw_node_t *n = NSBC_CONTAINER_OF(pos, tw_node_t, link);
        if (n->cancelled) {
            nsbc_list_del(pos);
            n->queued = 0;
            continue;
        }
        if (tw_ticks(w, n->expire_ms) <= now_tick) {
            /* 保持 queued=1：节点在 fired 链上时仍挂在有效链表中，
             * 并发 tw_del/tw_mod 可凭同一把锁真实摘除，tw_add 拒绝重插；
             * 待 tw_advance 锁内逐节点弹出时才清 queued=0。 */
            nsbc_list_del(pos);
            nsbc_list_append(fired, pos);
        }
    }
}

uint32_t tw_advance(tw_t *w, uint64_t now_ms)
{
    nsbc_node_t fired;
    nsbc_node_init(&fired);
    uint32_t fired_n = 0;

    pthread_mutex_lock(&w->lock);
    if (now_ms <= w->now_ms) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }
    w->now_ms = now_ms;
    uint64_t now_tick = tw_ticks(w, now_ms);

    /* 修复 catch-up 风暴（BUG-TW-001）：
     *
     * 旧实现：for (t = start+1; t <= end; ++t) 逐 tick 推进，每 tick
     *   tw_drain_slot → 未到期 tw_enqueue 重挂。ticker 线程一旦被阻塞
     *   （比如 worker 抢 CPU、pthread_mutex_lock 争用），一次性 catch-up
     *   可能是几千 tick → 几千次 drain_slot × L1/L2 级联重挂 × L0 重挂
     *   → tw_enqueue 占 70% CPU，进程看起来没死但一颗核被吃满。
     *
     * 新实现：一次性扫描所有 slot，fire 已到期 node，未到期原地保留。
     *   O(TW_N0 + TW_N1 + TW_N2) = O(1152) 次 slot 检查，与 catch-up
     *   tick 数完全解耦。tw_enqueue 只在 tw_add/tw_mod 业务线程路径
     *   被调，advance 里零调用。
     *
     * 槽位语义：slot 索引编码 deadline 桶（L0=最近、L1=中层、L2=远期），
     * 每个 node 的 expire_ms 存精确到期时间 —— tw_ticks(w, expire_ms)
     * 与 now_tick 比较就能判断是否到期，与它挂在哪个 level 无关。
     * 旧代码的 L1/L2→L0 级联只是为了让下次 tick 推进时能 drain，
     * 我们直接 fire 所有已到期的，级联就不需要了。 */
    for (int lvl = 0; lvl < TW_LEVELS; ++lvl) {
        nsbc_node_t *slots = w->lv[lvl].slots;
        uint32_t     nslots = w->lv[lvl].nslots;
        for (uint32_t i = 0; i < nslots; ++i) {
            if (nsbc_list_empty(&slots[i]))
                continue;
            tw_collect_fired(w, &slots[i], now_tick, &fired);
        }
    }
    /* 必须先释放收集阶段持有的 w->lock 再进入下方逐个加锁弹出的分发循环，
     * 否则非递归互斥锁重入会立即自死锁（含 fired 为空的路径）。 */
    pthread_mutex_unlock(&w->lock);

    /* 锁外逐个分发：每轮重新持锁从 fired 弹出一个节点并清 queued=0，
     * 之后才解锁调 cb。避免旧实现"解锁后遍历栈上 fired 链"与外部
     * tw_add/tw_del 并发改写同一节点 link 指针撕裂链表/重入释放竞态；
     * 弹出后当前节点已摘链，回调内对自身 tw_add/tw_del 均安全。 */
    for (;;) {
        pthread_mutex_lock(&w->lock);
        if (nsbc_list_empty(&fired)) {
            pthread_mutex_unlock(&w->lock);
            break;
        }
        nsbc_node_t *pos = fired.next;
        nsbc_list_del(pos);
        tw_node_t *n = NSBC_CONTAINER_OF(pos, tw_node_t, link);
        n->queued = 0;
        n->cancelled = 0;
        tw_cb_fn cb = n->cb;
        void *arg = n->arg;
        ++fired_n;
        pthread_mutex_unlock(&w->lock);
        if (cb)
            cb(now_ms, arg);
    }
    return fired_n;
}

uint64_t tw_next_wait_ms(const tw_t *w)
{
    /* 调用点仅在推进线程；仍加锁保证与插入互斥的发布语义 */
    pthread_mutex_lock((pthread_mutex_t *)&w->lock);
    uint64_t now_tick = tw_ticks(w, w->now_ms);
    uint64_t ret = UINT64_MAX;
    /* L0：找最近非空槽 */
    for (uint32_t i = 1; i <= TW_N0; ++i) {
        uint32_t s = (uint32_t)(now_tick + i) & TW_M0;
        if (!nsbc_list_empty(&w->lv[0].slots[s])) {
            ret = i * w->tick_ms;
            break;
        }
    }
    if (ret == UINT64_MAX) {
        /* L1 非空：最近不超过一个 L0 跨度 */
        for (uint32_t i = 0; i < TW_N1; ++i) {
            uint32_t s = ((uint32_t)(now_tick >> TW_L0_BITS) + i) & TW_M1;
            if (!nsbc_list_empty(&w->lv[1].slots[s])) {
                ret = (uint64_t)TW_N0 * w->tick_ms;
                break;
            }
        }
    }
    if (ret == UINT64_MAX) {
        for (uint32_t i = 0; i < TW_N2; ++i) {
            uint32_t s =
                ((uint32_t)(now_tick >> (TW_L0_BITS + TW_LN_BITS)) + i) &
                TW_M2;
            if (!nsbc_list_empty(&w->lv[2].slots[s])) {
                ret = (uint64_t)TW_N0 * TW_N1 * w->tick_ms;
                break;
            }
        }
    }
    pthread_mutex_unlock((pthread_mutex_t *)&w->lock);
    return ret;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
