/* mem_rcu.c — RCU 宽限期回收（7.1.5：引用计数 + RCU，读侧无锁） */
#include "mem.h"

#include <pthread.h>
#include <stdatomic.h>   /* P1: _Atomic */
#include "nsbc_atomic.h"

#define N_EPOCHS 3

typedef struct rcu_node {
    struct rcu_node *next;
    mem_rcu_free_fn fn;
    void *ptr;
} rcu_node_t;

struct mem_rcu_reader {
    /* 0=静止（不在临界区）；否则为进入时 epoch+1（1..3） */
    nsbc_atomic_t state;
    struct mem_rcu *rcu;
    struct mem_rcu_reader *gnext;
};

struct mem_rcu {
    pthread_mutex_t lock;           /* 仅写者回收路径使用，读侧不碰 */
    nsbc_atomic_t epoch;              /* 0..2 循环 */
    rcu_node_t *limbo[N_EPOCHS];
    mem_rcu_reader_t *readers;
    uint64_t nretired;
    uint64_t nreclaimed;
    _Atomic int destroyed;           /* P1: 销毁标记 — 1=thread_join 拒绝，thread_leave 跳过链表操作 */
    _Atomic int refcount;            /* P1: 引用计数 — 初始 1(destroy 方持)，join+1，destroy-1，leave-1，到 0 才 free r */
};

mem_rcu_t *mem_rcu_create(void)
{
    mem_rcu_t *r = (mem_rcu_t *)calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    if (pthread_mutex_init(&r->lock, NULL) != 0) {
        free(r);
        return NULL;
    }
    r->epoch = (0);
    /* P1: 初始化引用计数 = 1（destroy 方持有）
     * 初始 destroyed=0 — calloc 已清零 */
    atomic_init(&r->refcount, 1);
    return r;
}

static void free_list(mem_rcu_t *r, rcu_node_t **head)
{
    rcu_node_t *n = *head;
    while (n) {
        rcu_node_t *next = n->next;
        n->fn(n->ptr);
        free(n);
        __atomic_fetch_add(&r->nreclaimed, 1, __ATOMIC_RELAXED);
        n = next;
    }
    *head = NULL;
}

void mem_rcu_destroy(mem_rcu_t *r)
{
    if (!r)
        return;
    /* 持 r->lock 置 destroyed=1：与 thread_join（同锁内查 destroyed 再加 refcnt）互斥，
     * 杜绝“join 查到未销毁、尚未加引用时 destroy 释放 r”的 UAF。 */
    pthread_mutex_lock(&r->lock);
    atomic_store(&r->destroyed, 1);
    for (int i = 0; i < N_EPOCHS; i++)
        free_list(r, &r->limbo[i]);
    pthread_mutex_unlock(&r->lock);

    /* P1: 释放 destroy 方自己持有的引用 */
    int rc = atomic_fetch_sub(&r->refcount, 1);
    if (rc == 1) {
        /* 引用计数归零 — 没有未退出的 reader 线程 */
        pthread_mutex_destroy(&r->lock);
        free(r);
    }
    /* else: 还有 reader 线程持有 refcount，等最后一个 thread_leave 来 free */
}

mem_rcu_reader_t *mem_rcu_thread_join(mem_rcu_t *r)
{
    if (!r)
        return NULL;
    mem_rcu_reader_t *rd =
        (mem_rcu_reader_t *)calloc(1, sizeof(*rd));
    if (!rd)
        return NULL;
    rd->state = (0);
    rd->rcu = r;

    pthread_mutex_lock(&r->lock);
    if (atomic_load(&r->destroyed)) {
        pthread_mutex_unlock(&r->lock);
        free(rd);
        return NULL;
    }
    /* P1: 持锁内先加引用再挂链表（rd 生命周期由调用者持有，未链入前其它读者不碰） */
    atomic_fetch_add(&r->refcount, 1);
    rd->gnext = r->readers;
    r->readers = rd;
    pthread_mutex_unlock(&r->lock);
    return rd;
}

void mem_rcu_thread_leave(mem_rcu_reader_t *rd)
{
    if (!rd)
        return;
    mem_rcu_t *r = rd->rcu;

    /* rd 自身持有 r 的引用直到函数末尾才减，故 r/r->lock 必然存活。
     * 无论 destroyed 与否都在锁内摘链后再 free(rd)，避免 advance_locked 遍历到悬空 rd。 */
    if (r != NULL) {
        pthread_mutex_lock(&r->lock);
        mem_rcu_reader_t **pp = &r->readers;
        while (*pp && *pp != rd)
            pp = &(*pp)->gnext;
        if (*pp)
            *pp = rd->gnext;
        pthread_mutex_unlock(&r->lock);
    }

    free(rd);

    /* P1: 释放自己的引用 — 如果是最后一个引用，free r */
    if (r != NULL) {
        int rc = atomic_fetch_sub(&r->refcount, 1);
        if (rc == 1) {
            pthread_mutex_destroy(&r->lock);
            free(r);
        }
    }
}

void mem_rcu_read_lock(mem_rcu_reader_t *rd)
{
    if (!rd)
        return;
    /* 先宣告 epoch（seq_cst：宣告不得与后续数据读重排），再读数据 */
    unsigned e = __atomic_load_n((&rd->rcu->epoch), __ATOMIC_ACQUIRE);
    __atomic_store_n((&rd->state), (e + 1), __ATOMIC_SEQ_CST);
}

void mem_rcu_read_unlock(mem_rcu_reader_t *rd)
{
    /* seq_cst：临界区内的数据访问不得与宣告清除重排 */
    __atomic_store_n((&rd->state), (0), __ATOMIC_SEQ_CST);
}

/* 调用方持有 r->lock。返回 1=推进了一个宽限期，0=仍有读者停留在旧 epoch */
static int advance_locked(mem_rcu_t *r)
{
    unsigned e = __atomic_load_n((&r->epoch), __ATOMIC_ACQUIRE);
    for (mem_rcu_reader_t *rd = r->readers; rd; rd = rd->gnext) {
        unsigned s = __atomic_load_n((&rd->state), __ATOMIC_ACQUIRE);
        if (s != 0 && s != e + 1)
            return 0;
    }

    unsigned newe = (e + 1) % N_EPOCHS;
    /* 推进后，(newe+1)%3 链上的对象已度过两个 epoch 推进，安全释放 */
    free_list(r, &r->limbo[(newe + 1) % N_EPOCHS]);
    __atomic_store_n((&r->epoch), (newe), __ATOMIC_RELEASE);
    return 1;
}

int mem_rcu_advance(mem_rcu_t *r)
{
    if (!r)
        return NSBC_INVAL;
    /* 仅推一个 epoch 并无任何 join/睡眠阻塞，可在 ticker 周期安全调用 */
    pthread_mutex_lock(&r->lock);
    if (atomic_load(&r->destroyed)) {
        pthread_mutex_unlock(&r->lock);
        return NSBC_ERR;
    }
    int ok = advance_locked(r);
    pthread_mutex_unlock(&r->lock);
    return ok ? NSBC_OK : NSBC_ERR;
}

void mem_rcu_retire(mem_rcu_t *r, void *ptr, mem_rcu_free_fn fn)
{
    if (!r || !ptr || !fn)
        return;

    rcu_node_t *n = (rcu_node_t *)malloc(sizeof(*n));
    if (!n) {
        /* OOM 退化为立即归还，绝不静默丢弃指针造成永久泄漏 */
        fn(ptr);
        return;
    }
    n->ptr = ptr;
    n->fn = fn;
    n->next = NULL;

    pthread_mutex_lock(&r->lock);
    if (atomic_load(&r->destroyed)) {
        pthread_mutex_unlock(&r->lock);
        free(n);
        fn(ptr);
        return;
    }
    unsigned e = __atomic_load_n((&r->epoch), __ATOMIC_ACQUIRE);
    n->next = r->limbo[e];
    r->limbo[e] = n;
    __atomic_fetch_add(&r->nretired, 1, __ATOMIC_RELAXED);
    /* 每次 retire 只推 1 个 epoch：新入 limbo[e] 的节点至少还要再经一次成功推进
     * （e+1→e+2，且旧 epoch 读者全部退出临界区）才会释放，不在 retire 内当场回收。 */
    (void)advance_locked(r);
    pthread_mutex_unlock(&r->lock);
}

uint64_t mem_rcu_pending(const mem_rcu_t *r)
{
    if (!r)
        return 0;
    uint64_t rec = __atomic_load_n(&r->nreclaimed, __ATOMIC_RELAXED);
    uint64_t ret = __atomic_load_n(&r->nretired, __ATOMIC_RELAXED);
    return ret > rec ? ret - rec : 0;
}

uint64_t mem_rcu_reclaimed(const mem_rcu_t *r)
{
    return r ? __atomic_load_n(&r->nreclaimed, __ATOMIC_RELAXED) : 0;
}

static void rcu_release_obj(void *obj)
{
    mem_obj_release(obj);
}

void mem_rcu_retire_obj(mem_rcu_t *r, void *obj)
{
    mem_rcu_retire(r, obj, rcu_release_obj);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
