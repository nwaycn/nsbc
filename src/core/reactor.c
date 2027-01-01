#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "reactor.h"
#include "nsbc_atomic.h"

#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include "log.h"

typedef struct {
    reactor_cb_fn cb;
    void *arg;
} slot_t;

typedef struct reactor_call {
    struct reactor_call *next;
    reactor_task_fn fn;
    void *arg;
    pthread_mutex_t lock;
    pthread_cond_t done_cond;
    int result;
    int done;
} reactor_call_t;

struct reactor {
    int epfd;
    int wake_fd;
    int max_events;
    struct epoll_event *events;
    slot_t *slots;     /* fd → 回调（fd 直查，容量=fd 高水位） */
    int slots_cap;
    nsbc_atomic_t stop;
    pthread_t owner;      /* P1-9：当前允许内联执行 reactor_call 的线程 */
    pthread_t creator;    /* 创建者线程（main），多 Reactor 线程退出后恢复 */
    int loop_exited;      /* P1-9：loop 线程已退出（受 task_lock 保护） */
    pthread_mutex_t task_lock;
    pthread_mutex_t inline_lock; /* loop_exited 停机内联执行与收尾 drain 互斥 */
    reactor_call_t *task_head;
    reactor_call_t *task_tail;
    uint32_t task_count;
    int task_queue_initialized;
    int task_started;
    int task_closing;
    int wait_active;
    uint64_t task_submitted;
    uint64_t task_completed;
    uint64_t task_rejected;
};

static void reactor_wake(reactor_t *r)
{
    uint64_t one = 1;
    ssize_t n;
    do {
        n = write(r->wake_fd, &one, sizeof(one));
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno != EAGAIN)
        llog(LOG_WARN, "reactor", "wake eventfd write failed errno=%d", errno);
}

static void reactor_drain_wake_fd(reactor_t *r)
{
    uint64_t value;
    for (;;) {
        ssize_t n = read(r->wake_fd, &value, sizeof(value));
        if (n == (ssize_t)sizeof(value))
            continue;
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN)
            return;
        if (n == 0)
            return;
        llog(LOG_WARN, "reactor", "wake eventfd read failed errno=%d", errno);
        return;
    }
}

/* 慢回调诊断专用：dladdr 反查符号名（仅在 >500ms 极低频 WARN 分支调用，不进热路径） */
static void cb_sym_desc(uintptr_t fn_addr, char *buf, size_t cap)
{
    Dl_info di;
    memset(&di, 0, sizeof(di));
    if (fn_addr != 0 && dladdr((void *)fn_addr, &di) != 0 &&
        di.dli_sname != NULL) {
        unsigned long off = di.dli_saddr != NULL
            ? (unsigned long)(fn_addr - (uintptr_t)di.dli_saddr) : 0UL;
        snprintf(buf, cap, "%.200s+%#lx", di.dli_sname, off);
    } else {
        snprintf(buf, cap, "unknown");
    }
}

static unsigned reactor_run_tasks(reactor_t *r, unsigned budget)
{
    /* P3-20：队列为空时直接返回，避免每个 epoll 批次都进 task_lock。
     * task_count 用原子读作提示；提交方入队后会 reactor_wake，
     * 即便此处漏判，下一轮 epoll 也会立即被唤醒并拾取。 */
    if (__atomic_load_n(&r->task_count, __ATOMIC_ACQUIRE) == 0)
        return 0;
    unsigned done = 0;
    while (done < budget) {
        pthread_mutex_lock(&r->task_lock);
        reactor_call_t *task = r->task_head;
        if (task) {
            r->task_head = task->next;
            if (!r->task_head)
                r->task_tail = NULL;
            /* 与无锁快路径的 __atomic_load_n 配对，避免混用非原子读写 */
            __atomic_sub_fetch(&r->task_count, 1, __ATOMIC_RELEASE);
        }
        pthread_mutex_unlock(&r->task_lock);
        if (!task)
            break;

        /* P2-2：慢任务 watchdog — 队列任务仅跨线程投递时运行，计时开销极低 */
        struct timespec tt0, tt1;
        int have_tt0 = clock_gettime(CLOCK_MONOTONIC, &tt0) == 0;
        int result = task->fn(task->arg);
        if (have_tt0 && clock_gettime(CLOCK_MONOTONIC, &tt1) == 0) {
            int64_t tns = (int64_t)(tt1.tv_sec - tt0.tv_sec) * 1000000000LL
                        + (int64_t)tt1.tv_nsec - (int64_t)tt0.tv_nsec;
            unsigned long tms = tns > 0 ? (unsigned long)(tns / 1000000LL) : 0UL;
            if (tms > 500) {
                static uint32_t slow_task_n = 0;
                if (slow_task_n++ % 10 == 0) {
                    char sym[256];
                    cb_sym_desc((uintptr_t)task->fn, sym, sizeof(sym));
                    llog(LOG_WARN, "reactor",
                         "slow task %lu ms fn=%p (%s) arg=%p (slow_task_n=%u)",
                         tms, (void *)(uintptr_t)task->fn, sym,
                         task->arg, slow_task_n);
                }
            }
        }
        pthread_mutex_lock(&task->lock);
        task->result = result;
        task->done = 1;
        int signal_rc = pthread_cond_signal(&task->done_cond);
        if (signal_rc != 0) {
            llog(LOG_CRIT, "reactor", "command completion signal failed rc=%d",
                 signal_rc);
            abort();
        }
        pthread_mutex_unlock(&task->lock);

        pthread_mutex_lock(&r->task_lock);
        ++r->task_completed;
        int pending = r->task_count != 0;
        pthread_mutex_unlock(&r->task_lock);
        ++done;

        if (reactor_stopping(r))
            budget = UINT_MAX;
        else if (pending && done >= budget)
            reactor_wake(r);
    }
    return done;
}

reactor_t *reactor_create(int max_events)
{
    reactor_t *r = calloc(1, sizeof(*r));
    if (!r)
        return NULL;
    r->max_events = max_events > 0 ? max_events : 256;
    r->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (r->epfd < 0) {
        free(r);
        return NULL;
    }
    r->wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (r->wake_fd < 0) {
        close(r->epfd);
        free(r);
        return NULL;
    }
    struct epoll_event wake_event;
    memset(&wake_event, 0, sizeof(wake_event));
    wake_event.events = EPOLLIN;
    wake_event.data.fd = r->wake_fd;
    if (epoll_ctl(r->epfd, EPOLL_CTL_ADD, r->wake_fd, &wake_event) < 0) {
        close(r->wake_fd);
        close(r->epfd);
        free(r);
        return NULL;
    }
    r->events = calloc((size_t)r->max_events, sizeof(struct epoll_event));
    r->slots_cap = 1024;
    r->slots = calloc((size_t)r->slots_cap, sizeof(slot_t));
    if (!r->events || !r->slots) {
        close(r->wake_fd);
        close(r->epfd);
        free(r->events);
        free(r->slots);
        free(r);
        return NULL;
    }
    if (pthread_mutex_init(&r->task_lock, NULL) != 0) {
        close(r->wake_fd);
        close(r->epfd);
        free(r->events);
        free(r->slots);
        free(r);
        return NULL;
    }
    if (pthread_mutex_init(&r->inline_lock, NULL) != 0) {
        pthread_mutex_destroy(&r->task_lock);
        close(r->wake_fd);
        close(r->epfd);
        free(r->events);
        free(r->slots);
        free(r);
        return NULL;
    }
    r->task_queue_initialized = 1;
    r->owner = pthread_self();
    r->creator = r->owner;
    return r;
}

/* P1-9 RACE-FIX：多 Reactor 的 owner 归属。
 *
 * 原实现：所有 reactor 由 main 线程创建 → owner 恒为 main。reactor[1..N-1]
 * 的 reactor_call 从 main 线程发出时走 pthread_equal(owner) 快捷路径，
 * 于是在 main 线程里直接改写目标 Reactor 的 slots/epoll，与目标线程
 * reactor_wait 并发 → data race。
 *
 * 修复：Reactor 线程启动时把 owner 绑定到真实的 loop 线程，跨线程调用
 * 一律走任务队列；线程退出前恢复为创建者（main），保证停机阶段
 * modmgr_stop_all 的 reactor_call（rtp_relay_stop）仍可在 main 线程内联清理。 */
static __thread reactor_t *tls_inline_reactor; /* 停机内联重入检测，防同线程嵌套自死锁 */

void reactor_bind_owner_current(reactor_t *r)
{
    if (!r) return;
    pthread_mutex_lock(&r->task_lock);
    if (!r->loop_exited)
        r->owner = pthread_self();
    pthread_mutex_unlock(&r->task_lock);
}

/* P1-9：loop 线程退出后的最终收尾。
 * 在 task_lock 保护下置 loop_exited：
 *   - 之后 reactor_call 在锁内看到 loop_exited → 在 inline_lock 下由调用方执行，
 *     不会把任务投进无人消费的队列后永久阻塞，也不会与收尾 drain 并发跑 fn；
 *   - 之前已入队的任务由本函数在 inline_lock 内 drain 完成。 */
void reactor_mark_loop_exited(reactor_t *r)
{
    if (!r) return;
    pthread_mutex_lock(&r->task_lock);
    r->loop_exited = 1;
    pthread_mutex_unlock(&r->task_lock);
    /* 兜底：执行置位前已入队的任务，避免其调用方永久 cond_wait。
     * 与后续 loop_exited 分支的 reactor_call 同持 inline_lock，串行收尾。 */
    pthread_mutex_lock(&r->inline_lock);
    reactor_t *prev = tls_inline_reactor;
    tls_inline_reactor = r;
    (void)reactor_run_tasks(r, UINT_MAX);
    tls_inline_reactor = prev;
    pthread_mutex_unlock(&r->inline_lock);
}

int reactor_is_current(const reactor_t *r)
{
    if (!r)
        return 0;
    pthread_mutex_lock((pthread_mutex_t *)&r->task_lock);
    int yes = !r->loop_exited && pthread_equal(pthread_self(), r->owner);
    pthread_mutex_unlock((pthread_mutex_t *)&r->task_lock);
    return yes;
}

int reactor_destroy(reactor_t *r)
{
    if (!r)
        return NSBC_OK;
#ifdef NSBC_REACTOR_OWNER_CHECK
    /* P3: 多 reactor 场景下 reactor[1..N-1] 线程退出时自 destroy，
     * 但 reactor owner 是 main 线程（预创建时设定）。生产构建关闭此检查。
     * wait_active=0 + 无 pending commands 保证安全。 */
    if (!pthread_equal(pthread_self(), r->owner)) {
        llog(LOG_WARN, "reactor",
             "destroy must run on owner thread (debug check)");
        return NSBC_PERM_DENIED;
    }
#endif
    if (r->wait_active) {
        llog(LOG_WARN, "reactor", "destroy refused while reactor_wait is active");
        return NSBC_BUSY;
    }
    if (r->task_queue_initialized) {
        pthread_mutex_lock(&r->task_lock);
        r->task_closing = 1;
        uint32_t pending = r->task_count;
        if (pending != 0) {
            pthread_mutex_unlock(&r->task_lock);
            llog(LOG_WARN, "reactor",
                 "destroy refused with %u queued commands", pending);
            return NSBC_BUSY;
        }
        pthread_mutex_unlock(&r->task_lock);
        pthread_mutex_destroy(&r->task_lock);
    }
    pthread_mutex_destroy(&r->inline_lock);
    close(r->wake_fd);
    close(r->epfd);
    free(r->events);
    free(r->slots);
    free(r);
    return NSBC_OK;
}

static int slot_ensure(reactor_t *r, int fd)
{
    if (!r || fd < 0)
        return NSBC_INVAL;
    if (fd < r->slots_cap)
        return NSBC_OK;
    int nc = r->slots_cap;
    while (nc <= fd) {
        if (nc > INT_MAX / 2)
            return NSBC_NOSPC;
        nc *= 2;
    }
    if ((size_t)nc > SIZE_MAX / sizeof(slot_t))
        return NSBC_NOMEM;
    slot_t *ns = realloc(r->slots, (size_t)nc * sizeof(slot_t));
    if (!ns)
        return NSBC_NOMEM;
    memset(ns + r->slots_cap, 0,
           (size_t)(nc - r->slots_cap) * sizeof(slot_t));
    r->slots = ns;
    r->slots_cap = nc;
    return NSBC_OK;
}

int reactor_add(reactor_t *r, int fd, uint32_t events, reactor_cb_fn cb,
                void *arg)
{
    if (!r || !cb || fd == r->wake_fd)
        return NSBC_INVAL;

#ifdef NSBC_DEBUG_REACTOR_SLOTS
    llog(LOG_DEBUG, "reactor",
         "reactor_add ENTER r=%p epfd=%d fd=%d events=%u wake_fd=%d",
         (void *)r, r->epfd, fd, (unsigned)events, r->wake_fd);
#endif
#ifdef NSBC_REACTOR_OWNER_CHECK
    if (!pthread_equal(pthread_self(), r->owner)) {
        llog(LOG_WARN, "reactor",
             "add must run on owner thread (debug check)");
        return NSBC_PERM_DENIED;
    }
#endif
    int rc = slot_ensure(r, fd);
    if (rc != NSBC_OK)
        return rc;
    /* 先填 slots 再 epoll_ctl ADD，避免 fd 就绪事件先于 cb/arg 写入到达被丢弃（ET 下尤甚）；
     * ADD 失败恢复原槽位内容（兼容重复 ADD 报 EEXIST 时保留旧注册）。 */
    slot_t old_slot = r->slots[fd];
    r->slots[fd].cb = cb;
    r->slots[fd].arg = arg;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.fd = fd;
    if (epoll_ctl(r->epfd, EPOLL_CTL_ADD, fd, &ev) < 0) {
        r->slots[fd] = old_slot;
        llog(LOG_ERR, "reactor",
             "reactor_add: epoll_ctl(ADD) FAILED epfd=%d fd=%d errno=%d(%s)",
             r->epfd, fd, errno, strerror(errno));
        return NSBC_ERR;
    }
#ifdef NSBC_DEBUG_REACTOR_SLOTS
    llog(LOG_DEBUG, "reactor",
         "reactor_add OK epfd=%d fd=%d slots[%d].cb=%p",
         r->epfd, fd, fd, (void *)r->slots[fd].cb);
#endif
    return NSBC_OK;
}

int reactor_mod(reactor_t *r, int fd, uint32_t events)
{
    if (!r || fd < 0 || fd == r->wake_fd)
        return NSBC_INVAL;
    struct epoll_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.events = events;
    ev.data.fd = fd;
    return epoll_ctl(r->epfd, EPOLL_CTL_MOD, fd, &ev) < 0 ? NSBC_ERR
                                                           : NSBC_OK;
}

int reactor_del(reactor_t *r, int fd)
{
#ifdef NSBC_DEBUG_REACTOR_SLOTS
    llog(LOG_DEBUG, "reactor",
         "del ENTER r=%p fd=%d wake_fd=%d slots_cap=%zu",
         (void*)r, fd, r ? r->wake_fd : -1, r ? r->slots_cap : 0);
#endif
    if (!r || fd < 0 || fd == r->wake_fd) {
#ifdef NSBC_DEBUG_REACTOR_SLOTS
        llog(LOG_DEBUG, "reactor", "del REJECTED r=%p fd=%d (INVAL)", (void*)r, fd);
#endif
        return NSBC_INVAL;
    }
#ifdef NSBC_REACTOR_OWNER_CHECK
    if (!pthread_equal(pthread_self(), r->owner)) {
        llog(LOG_WARN, "reactor",
             "del must run on owner thread (debug check)");
        return NSBC_PERM_DENIED;
    }
#endif

    /* ★ 防御性幂等：如果 slots[fd].cb 已经是 NULL，说明要么没注册过要么已经被删过了。
     * 跳过 epoll_ctl DEL（会 ENOENT），直接返回 OK。
     * 典型场景：obs 的 EPOLLHUP 和 EPOLLIN 同 batch 触发，HUP 先 dispatch 调 reactor_del，
     * 同 batch 后续 EPOLLIN dispatch 到同一 fd 时 callback 又调 reactor_del → 第二次幂等跳过。 */
    if (fd < r->slots_cap && r->slots[fd].cb == NULL) {
        llog(LOG_DEBUG, "reactor",
             "del fd=%d ALREADY NULL cb (idempotent skip)", fd);
        return NSBC_OK;
    }

    /* ★ slots 清理必须在 epoll_ctl 之前 —— 即使 EPOLL_CTL_DEL 失败
     * (fd 未被监控、epfd 关闭等边界情况)，也要先置 cb/arg=NULL，
     * 防止 reactor_wait dispatch 残留事件到已释放的 arg。 */
    if (fd >= 0 && fd < r->slots_cap) {
        r->slots[fd].cb = NULL;
        r->slots[fd].arg = NULL;
#ifdef NSBC_DEBUG_REACTOR_SLOTS
        llog(LOG_DEBUG, "reactor", "del fd=%d slots cleared (cb=NULL)", fd);
#endif
    } else {
#ifdef NSBC_DEBUG_REACTOR_SLOTS
        llog(LOG_DEBUG, "reactor",
             "del fd=%d SKIP slots clear (fd >= slots_cap=%zu)",
             fd, r->slots_cap);
#endif
    }
    if (epoll_ctl(r->epfd, EPOLL_CTL_DEL, fd, NULL) < 0) {
        llog(LOG_ERR, "reactor",
             "del fd=%d epoll_ctl DEL FAILED errno=%d(%s) (slots already cleared)",
             fd, errno, strerror(errno));
        return NSBC_ERR;
    }
#ifdef NSBC_DEBUG_REACTOR_SLOTS
    llog(LOG_DEBUG, "reactor", "del fd=%d OK (epoll DEL + slots cleared)", fd);
#endif
    return NSBC_OK;
}

int reactor_call(reactor_t *r, reactor_task_fn fn, void *arg)
{
    if (!r || !fn)
        return NSBC_INVAL;
    /* 同一 reactor 的停机内联嵌套调用直接内联，避免 inline_lock 非重入自死锁 */
    if (tls_inline_reactor == r)
        return fn(arg);

    /* owner 与 loop_exited 统一在 task_lock 内读，与 bind/mark_loop_exited 写入互斥。
     * 保持常规“owner 同步内联执行”语义不变（调用方依赖返回值与同步副作用）。 */
    pthread_mutex_lock(&r->task_lock);
    int is_owner_inline = !r->loop_exited && pthread_equal(pthread_self(), r->owner);
    int loop_exited = r->loop_exited;
    pthread_mutex_unlock(&r->task_lock);
    if (is_owner_inline)
        return fn(arg);
    if (loop_exited) {
        /* loop 已退出：与收尾 drain 及其它线程内联调用串行执行，杜绝多执行者并发 */
        pthread_mutex_lock(&r->inline_lock);
        reactor_t *prev = tls_inline_reactor;
        tls_inline_reactor = r;
        int rc = fn(arg);
        tls_inline_reactor = prev;
        pthread_mutex_unlock(&r->inline_lock);
        return rc;
    }

    reactor_call_t task;
    memset(&task, 0, sizeof(task));
    task.fn = fn;
    task.arg = arg;
    if (pthread_mutex_init(&task.lock, NULL) != 0)
        return NSBC_ERR;
    if (pthread_cond_init(&task.done_cond, NULL) != 0) {
        pthread_mutex_destroy(&task.lock);
        return NSBC_ERR;
    }

    pthread_mutex_lock(&r->task_lock);
    /* P1-9：loop 线程已退出 → 没有消费者，直接在调用方线程执行（停机清理路径） */
    if (r->loop_exited) {
        pthread_mutex_unlock(&r->task_lock);
        pthread_cond_destroy(&task.done_cond);
        pthread_mutex_destroy(&task.lock);
        pthread_mutex_lock(&r->inline_lock);
        reactor_t *prev = tls_inline_reactor;
        tls_inline_reactor = r;
        int rc = fn(arg);
        tls_inline_reactor = prev;
        pthread_mutex_unlock(&r->inline_lock);
        return rc;
    }
    if (r->task_closing) {
        ++r->task_rejected;
        pthread_mutex_unlock(&r->task_lock);
        pthread_cond_destroy(&task.done_cond);
        pthread_mutex_destroy(&task.lock);
        return NSBC_SHUTDOWN;
    }
    if (!r->task_started) {
        ++r->task_rejected;
        pthread_mutex_unlock(&r->task_lock);
        pthread_cond_destroy(&task.done_cond);
        pthread_mutex_destroy(&task.lock);
        return NSBC_AGAIN;
    }
    if (r->task_count >= REACTOR_TASK_QUEUE_CAP) {
        ++r->task_rejected;
        pthread_mutex_unlock(&r->task_lock);
        pthread_cond_destroy(&task.done_cond);
        pthread_mutex_destroy(&task.lock);
        return NSBC_NOSPC;
    }
    if (r->task_tail)
        r->task_tail->next = &task;
    else
        r->task_head = &task;
    r->task_tail = &task;
    /* 与无锁快路径的 __atomic_load_n 配对，避免混用非原子读写 */
    __atomic_add_fetch(&r->task_count, 1, __ATOMIC_RELEASE);
    ++r->task_submitted;
    pthread_mutex_unlock(&r->task_lock);
    reactor_wake(r);

    pthread_mutex_lock(&task.lock);
    while (!task.done) {
        int wait_rc = pthread_cond_wait(&task.done_cond, &task.lock);
        if (wait_rc != 0) {
            llog(LOG_CRIT, "reactor", "command wait failed rc=%d", wait_rc);
            abort();
        }
    }
    int result = task.result;
    pthread_mutex_unlock(&task.lock);
    pthread_cond_destroy(&task.done_cond);
    pthread_mutex_destroy(&task.lock);
    return result;
}

void reactor_get_task_stats(const reactor_t *r, reactor_task_stats_t *out)
{
    if (!r || !out)
        return;
    pthread_mutex_lock((pthread_mutex_t *)&r->task_lock);
    out->queued = r->task_count;
    out->submitted = r->task_submitted;
    out->completed = r->task_completed;
    out->rejected = r->task_rejected;
    pthread_mutex_unlock((pthread_mutex_t *)&r->task_lock);
}

void reactor_stop(reactor_t *r)
{
    if (!r)
        return;
    pthread_mutex_lock(&r->task_lock);
    r->task_closing = 1;
    sat_write(r->stop, 1);
    pthread_mutex_unlock(&r->task_lock);
    reactor_wake(r);
}

int reactor_stopping(const reactor_t *r)
{
    return r && sat_read(((reactor_t *)r)->stop) != 0;
}

int reactor_wait(reactor_t *r, int timeout_ms)
{
    if (!r)
        return NSBC_INVAL;
#ifdef NSBC_REACTOR_OWNER_CHECK
    /* P3: 多 reactor 场景下 reactor[1..N-1] 的 reactor 在线程启动前预创建（owner=main），
     * 然后各 pthread 调 reactor_wait。owner 检查在 debug 构建开启，生产构建关闭。
     * wait_active 标志已防护多线程并发 reactor_wait。 */
    if (!pthread_equal(pthread_self(), r->owner))
        return NSBC_PERM_DENIED;
#endif
    if (r->wait_active)
        return NSBC_BUSY;
    r->wait_active = 1;
    pthread_mutex_lock(&r->task_lock);
    r->task_started = 1;
    pthread_mutex_unlock(&r->task_lock);
    if (reactor_stopping(r)) {
        (void)reactor_run_tasks(r, UINT_MAX);
        r->wait_active = 0;
        return 0;
    }
    int n;
    do {
        n = epoll_wait(r->epfd, r->events, r->max_events, timeout_ms);
    } while (n < 0 && errno == EINTR && !reactor_stopping(r));
    if (n < 0) {
        if (reactor_stopping(r)) {
            (void)reactor_run_tasks(r, UINT_MAX);
            r->wait_active = 0;
            return 0;
        }
        pthread_mutex_lock(&r->task_lock);
        r->task_closing = 1;
        sat_write(r->stop, 1);
        pthread_mutex_unlock(&r->task_lock);
        (void)reactor_run_tasks(r, UINT_MAX);
        r->wait_active = 0;
        return NSBC_ERR;
    }
    if (reactor_stopping(r)) {
        (void)reactor_run_tasks(r, UINT_MAX);
        r->wait_active = 0;
        return 0;
    }
    /* Reactor 慢处理 watchdog：
     * epoll_wait 返回后，若单个 fd callback 链总耗时 > 500ms → 打限频 WARN。
     * 慢速连接 / TLS 握手卡住 / 大包解析阻塞都会触发 — 帮运维定位 reactor 线程瓶颈。
     * 用 CLOCK_MONOTONIC 不受 NTP 跳变影响。 */
    struct timespec t0, t1;
    int have_t0 = clock_gettime(CLOCK_MONOTONIC, &t0) == 0;
    /* P2-2：记录批次内最慢的单次 fd 回调，批次超阈值时一并输出上下文 */
    unsigned long max_cb_ms = 0;
    int max_cb_fd = -1, max_cb_i = -1;
    uint32_t max_cb_ev = 0;
    reactor_cb_fn max_cb = NULL;
    for (int i = 0; i < n; ++i) {
        if (reactor_stopping(r)) {
            (void)reactor_run_tasks(r, UINT_MAX);
            break;
        }
        int fd = r->events[i].data.fd;
        if (fd == r->wake_fd) {
            reactor_drain_wake_fd(r);
            (void)reactor_run_tasks(r, (unsigned)r->max_events);
            continue;
        }
        if (fd < 0 || fd >= r->slots_cap) {
#ifdef NSBC_DEBUG_REACTOR_SLOTS
            llog(LOG_DEBUG, "reactor",
                 "i=%d fd=%d SKIP (fd out of slots_cap=%d)",
                 i, fd, r->slots_cap);
#endif
            continue;
        }
        /* ★ 同一 epoll batch 内同一 fd 可能出现在多个 events 位置
         *   （EPOLLIN/EPOLLHUP 分别被 LT 模式捕获）。callback 可能 free(arg) →
         *   同 batch 后续 dispatch 访问已释放内存 → UAF。
         *   一次性快照 cb 并判空后再读 arg：消除“检查后重读 cb 已被清 NULL”空指针调用。 */
        reactor_cb_fn cb = r->slots[fd].cb;
        if (!cb)
            continue;
        void *arg = r->slots[fd].arg;
        uint32_t ev_mask = r->events[i].events;
        struct timespec ct0, ct1;
        int have_ct0 = clock_gettime(CLOCK_MONOTONIC, &ct0) == 0;
        cb(fd, ev_mask, arg);
        if (have_ct0 && clock_gettime(CLOCK_MONOTONIC, &ct1) == 0) {
            int64_t cns = (int64_t)(ct1.tv_sec - ct0.tv_sec) * 1000000000LL
                        + (int64_t)ct1.tv_nsec - (int64_t)ct0.tv_nsec;
            unsigned long cms = cns > 0 ? (unsigned long)(cns / 1000000LL) : 0UL;
            if (cms >= max_cb_ms) {
                max_cb_ms = cms;
                max_cb_fd = fd;
                max_cb_i = i;
                max_cb_ev = ev_mask;
                max_cb = cb;
            }
            if (cms > 500) {
                static uint32_t slow_cb_n = 0;
                if (slow_cb_n++ % 10 == 0) {
                    char sym[256];
                    cb_sym_desc((uintptr_t)cb, sym, sizeof(sym));
                    llog(LOG_WARN, "reactor",
                         "slow fd callback %lu ms fd=%d slot_idx=%d ev=0x%x cb=%p (%s) arg=%p (slow_cb_n=%u)",
                         cms, fd, i, (unsigned)ev_mask,
                         (void *)(uintptr_t)cb, sym, arg, slow_cb_n);
                }
            }
        }
    }
    if (reactor_stopping(r))
        (void)reactor_run_tasks(r, UINT_MAX);
    else
        (void)reactor_run_tasks(r, (unsigned)r->max_events);
    if (have_t0 && clock_gettime(CLOCK_MONOTONIC, &t1) == 0) {
        int64_t elapsed_ns = (int64_t)(t1.tv_sec - t0.tv_sec) * 1000000000LL
                           + (int64_t)t1.tv_nsec - (int64_t)t0.tv_nsec;
        uint64_t elapsed_ms = elapsed_ns > 0 ? (uint64_t)elapsed_ns / 1000000ULL : 0;
        if (elapsed_ms > 500) {
            static uint32_t wd_n = 0;
            if (wd_n++ % 10 == 0) {
                char sym[256];
                cb_sym_desc((uintptr_t)max_cb, sym, sizeof(sym));
                llog(LOG_WARN, "reactor",
                     "slow batch %lu ms n=%d (wd_n=%u) max_cb_ms=%lu max_fd=%d max_i=%d max_ev=0x%x max_cb=%p (%s)",
                     (unsigned long)elapsed_ms, n, wd_n, max_cb_ms,
                     max_cb_fd, max_cb_i, (unsigned)max_cb_ev,
                     (void *)(uintptr_t)max_cb, sym);
            }
        }
    }
    r->wait_active = 0;
    return n;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
