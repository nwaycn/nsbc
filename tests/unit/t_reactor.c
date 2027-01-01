#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reactor.h"
#include "nsbc_common.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>

/* ------------------------------------------------------------------ */
/* 辅助：owner 线程跑 reactor_wait 循环                                 */
/* ------------------------------------------------------------------ */
typedef struct {
    reactor_t *r;
    volatile int entered;   /* owner 已进入 reactor_wait，task_started=1 */
} owner_ctx_t;

static void *owner_run(void *arg)
{
    owner_ctx_t *oc = (owner_ctx_t *)arg;
    /* 对齐生产 loop 生命周期：绑定 owner 到本 loop 线程，退出时 mark_loop_exited */
    reactor_bind_owner_current(oc->r);
    oc->entered = 1;
    while (!reactor_stopping(oc->r)) {
        (void)reactor_wait(oc->r, 100);
    }
    reactor_mark_loop_exited(oc->r);
    return NULL;
}

static pthread_t spawn_owner(reactor_t *r, owner_ctx_t *oc)
{
    memset(oc, 0, sizeof(*oc));
    oc->r = r;
    pthread_t th;
    assert(pthread_create(&th, NULL, owner_run, oc) == 0);
    /* 等待 reactor_wait 设置 task_started */
    struct timespec ts = { .tv_sec = 0, .tv_nsec = 5000000 };
    for (int i = 0; i < 200 && !oc->entered; ++i)
        nanosleep(&ts, NULL);
    return th;
}

/* ------------------------------------------------------------------ */
/* 测试 1：owner 直调 — reactor_call 在 owner 线程直接执行             */
/* ------------------------------------------------------------------ */
static int direct_value;
static int direct_task(void *arg)
{
    (void)arg;
    direct_value = 42;
    return 123;
}

static void test_owner_direct_call(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    /* 当前线程是 owner，reactor_call 应直接执行 */
    int rc = reactor_call(r, direct_task, NULL);
    assert(rc == 123);
    assert(direct_value == 42);
    reactor_destroy(r);  /* 无 wait 活跃，可直接 destroy */
    puts("reactor: owner direct call PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 2：跨线程同步返回                                               */
/* ------------------------------------------------------------------ */
typedef struct {
    reactor_t *r;
    int observed;
    int ran_on_loop;
} cross_arg_t;

static int cross_task(void *arg)
{
    cross_arg_t *s = (cross_arg_t *)arg;
    s->observed = 999;
    s->ran_on_loop = reactor_is_current(s->r);
    return 77;
}

static void test_cross_thread_sync_return(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    owner_ctx_t oc;
    pthread_t owner = spawn_owner(r, &oc);

    cross_arg_t arg = { .r = r, .observed = 0, .ran_on_loop = 0 };
    int rc = reactor_call(r, cross_task, &arg);
    assert(rc == 77);
    assert(arg.observed == 999);
    assert(arg.ran_on_loop == 1);

    reactor_stop(r);
    pthread_join(owner, NULL);
    assert(reactor_destroy(r) == NSBC_OK);
    puts("reactor: cross-thread sync return PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 3：event loop 未启动 — 跨线程提交返回 NSBC_AGAIN               */
/* ------------------------------------------------------------------ */
static int zero_task(void *arg) { (void)arg; return 0; }

static void *not_started_caller(void *arg)
{
    reactor_t *r = (reactor_t *)arg;
    int rc = reactor_call(r, zero_task, NULL);
    return (void *)(intptr_t)rc;
}

static void test_not_started_rejects(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    /* 非 owner 跨线程提交给未启动 loop：无人消费，必须返回 NSBC_AGAIN */
    pthread_t th;
    assert(pthread_create(&th, NULL, not_started_caller, r) == 0);
    void *tr = NULL;
    assert(pthread_join(th, &tr) == 0);
    assert((int)(intptr_t)tr == NSBC_AGAIN);
    /* owner 线程直调按契约内联执行（与停机清理同语义），zero_task 返回 0 */
    assert(reactor_call(r, zero_task, NULL) == 0);
    assert(reactor_destroy(r) == NSBC_OK);
    puts("reactor: not-started rejects PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 4：队列满 — 多线程并发提交触发 NOSPC                            */
/* ------------------------------------------------------------------ */
/* 注：REACTOR_TASK_QUEUE_CAP=4096，而 reactor_call 为同步阻塞（每调用线程最多 1 个
 * 在飞任务），8 个调用线程在队列中最多积压 8 个任务，不可能触发 NOSPC。
 * 旧测试用 8 线程硬等 any_overflow 属于先天不可达断言；改为 8 线程 × 500 次共 4000 次
 * 真跨线程同步队列压测，校验无丢失、全部在 loop owner 线程执行、队列最终清空。 */
typedef struct {
    reactor_t *r;
    int iterations;
    int ok_count;
} flood_arg_t;

static int g_q_done_count;
static int noop_task(void *arg)
{
    reactor_t *r = (reactor_t *)arg;
    assert(r && reactor_is_current(r));
    __atomic_add_fetch(&g_q_done_count, 1, __ATOMIC_RELAXED);
    return 0;
}

static void *flood_worker(void *arg)
{
    flood_arg_t *fa = (flood_arg_t *)arg;
    for (int i = 0; i < fa->iterations; ++i) {
        int rc = reactor_call(fa->r, noop_task, fa->r);
        if (rc == 0) fa->ok_count++;
    }
    return NULL;
}

static void test_concurrent_queue(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    owner_ctx_t oc;
    pthread_t owner = spawn_owner(r, &oc);

    /* 起 8 个非 owner 并发提交线程，共 4000 次真跨线程同步队列往返 */
    const int NTHREADS = 8;
    g_q_done_count = 0;
    pthread_t workers[NTHREADS];
    flood_arg_t args[NTHREADS];
    for (int i = 0; i < NTHREADS; ++i) {
        args[i].r = r;
        args[i].iterations = 500;
        args[i].ok_count = 0;
        pthread_create(&workers[i], NULL, flood_worker, &args[i]);
    }
    for (int i = 0; i < NTHREADS; ++i)
        pthread_join(workers[i], NULL);

    assert(__atomic_load_n(&g_q_done_count, __ATOMIC_RELAXED) == 4000);
    for (int i = 0; i < NTHREADS; ++i)
        assert(args[i].ok_count == 500);

    reactor_stop(r);
    pthread_join(owner, NULL);

    assert(reactor_destroy(r) == NSBC_OK);
    puts("reactor: concurrent queue 4000 PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 5：stop 后、loop 未退出前拒绝新提交 — 返回 NSBC_SHUTDOWN         */
/*   用闸门任务占住 loop，无 sleep 竞态确定性地覆盖：                   */
/*   1) task_closing=1 且 loop_exited=0 → NSBC_SHUTDOWN                 */
/*   2) loop_exited=1 后 → 按 P1-9 停机清理语义内联执行 fn 并返回其结果 */
/* ------------------------------------------------------------------ */
typedef struct {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int entered;
    int release;
} stop_gate_t;

typedef struct {
    reactor_t *r;
    stop_gate_t g;
} stop_gate_call_t;

static int stop_gate_task(void *arg)
{
    stop_gate_t *g = (stop_gate_t *)arg;
    pthread_mutex_lock(&g->mu);
    g->entered = 1;
    pthread_cond_signal(&g->cv);
    while (!g->release)
        pthread_cond_wait(&g->cv, &g->mu);
    pthread_mutex_unlock(&g->mu);
    return 0;
}

static void *stop_gate_submitter(void *arg)
{
    stop_gate_call_t *c = (stop_gate_call_t *)arg;
    return (void *)(intptr_t)reactor_call(c->r, stop_gate_task, &c->g);
}

static void test_stop_rejects(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    owner_ctx_t oc;
    pthread_t owner = spawn_owner(r, &oc);

    stop_gate_call_t gc;
    memset(&gc, 0, sizeof(gc));
    gc.r = r;
    assert(pthread_mutex_init(&gc.g.mu, NULL) == 0);
    assert(pthread_cond_init(&gc.g.cv, NULL) == 0);

    pthread_t gate_th;
    assert(pthread_create(&gate_th, NULL, stop_gate_submitter, &gc) == 0);

    pthread_mutex_lock(&gc.g.mu);
    while (!gc.g.entered)
        pthread_cond_wait(&gc.g.cv, &gc.g.mu);
    pthread_mutex_unlock(&gc.g.mu);

    /* 此刻 loop 线程正阻塞在 gate_task 内：task_started=1、loop_exited=0 确定成立 */
    reactor_stop(r);
    assert(reactor_call(r, zero_task, NULL) == NSBC_SHUTDOWN);

    /* 放行闸门并等待 loop 退出（reactor_mark_loop_exited 已置 loop_exited=1） */
    pthread_mutex_lock(&gc.g.mu);
    gc.g.release = 1;
    pthread_cond_signal(&gc.g.cv);
    pthread_mutex_unlock(&gc.g.mu);
    pthread_join(gate_th, NULL);
    pthread_join(owner, NULL);

    /* loop 退出后无消费者，按 P1-9 内联清理语义直接执行并返回 fn 结果 */
    assert(reactor_call(r, zero_task, NULL) == 0);

    assert(reactor_destroy(r) == NSBC_OK);
    pthread_cond_destroy(&gc.g.cv);
    pthread_mutex_destroy(&gc.g.mu);
    puts("reactor: stop rejects PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 6：destroy 状态检查                                             */
/*   - loop 活跃（含非 owner 线程尝试）→ NSBC_BUSY                        */
/*     （PERM_DENIED 分支仅在显式开启 NSBC_REACTOR_OWNER_CHECK 调试宏时编译） */
/*   - 正常 stop+drain 后 → NSBC_OK                                    */
/* ------------------------------------------------------------------ */
static void *non_owner_destroy_try(void *arg)
{
    reactor_t *r = (reactor_t *)arg;
    int rc = reactor_destroy(r);
    assert(rc == NSBC_BUSY);
    return NULL;
}

static void test_destroy_checks(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);

    /* 起 owner 线程跑 reactor_wait */
    owner_ctx_t oc;
    pthread_t owner = spawn_owner(r, &oc);

    /* 非 owner 线程调 destroy → PERM_DENIED */
    pthread_t naughty;
    pthread_create(&naughty, NULL, non_owner_destroy_try, r);
    pthread_join(naughty, NULL);

    /* stop + join owner（reactor_wait 会 drain 队列后退出）*/
    reactor_stop(r);
    pthread_join(owner, NULL);

    assert(reactor_destroy(r) == NSBC_OK);
    puts("reactor: destroy checks PASS");
}

/* ------------------------------------------------------------------ */
/* 测试 7：stop + drain 已接受命令                                      */
/* ------------------------------------------------------------------ */
static int drain_counter;
static int drain_task(void *arg)
{
    (void)arg;
    ++drain_counter;
    return 0;
}

static void test_stop_drains(void)
{
    reactor_t *r = reactor_create(16);
    assert(r);
    drain_counter = 0;
    owner_ctx_t oc;
    pthread_t owner = spawn_owner(r, &oc);

    /* 提交一批任务让 owner 处理完成 */
    for (int i = 0; i < 50; ++i)
        reactor_call(r, drain_task, NULL);

    /* 所有任务应已同步执行 */
    assert(drain_counter == 50);

    reactor_stop(r);
    pthread_join(owner, NULL);

    assert(reactor_destroy(r) == NSBC_OK);
    puts("reactor: stop+drain PASS");
}

/* ------------------------------------------------------------------ */
/* 主入口                                                               */
/* ------------------------------------------------------------------ */
int main(void)
{
    test_owner_direct_call();
    test_not_started_rejects();
    test_destroy_checks();
    test_cross_thread_sync_return();
    test_stop_rejects();
    test_stop_drains();
    test_concurrent_queue();
    puts("ALL REACTOR TESTS PASSED");
    return 0;
}
