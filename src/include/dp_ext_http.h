#ifndef NSBC_DP_EXT_HTTP_H
#define NSBC_DP_EXT_HTTP_H

/* dp_ext_http — Dialplan 外置路由决策 Application（骨架）
 *
 * 定位：等价 FreeSWITCH 的 mod_xml_curl（dialplan 查询外置）。
 *   dialplan reload JSON 的 app_chain 里写：
 *     {"app":"ext_http","data":"http://policy.local:8080/route"}
 *   data 可省略（用 config 的 dialplan.ext_http.url）。
 *
 * 非阻塞要求（NSBC 是 reactor，非 thread-per-session）：
 *   - reactor 线程内绝不调 cURL；
 *   - 命中缓存 → 立即返回；
 *   - 未命中 + on_miss=wait → 返回 APP_RC_PENDING，worker 线程取到结果后
 *     通过 20ms drain 定时器回到 reactor，再用 dp_sleep_add(...resume_idx+1, 1ms)
 *     续跑 app_chain（复用 dp_sleep 已验证的恢复路径）。
 *
 * 注册：app_builtin_register() 末尾调 dp_ext_http_register(reg)。
 */

#include "app_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 ext_http app（幂等，重复调用直接返回 OK） */
int dp_ext_http_register(app_reg_t *reg);

/* 关闭 worker 线程 / 释放缓存（进程退出或 config 关闭时） */
void dp_ext_http_stop(void);

/* 主动驱动一轮 drain（无 timer_wheel 环境或测试用；reactor 线程调用） */
void dp_ext_http_drain(void);

/* ---- 同步路由咨询：dialplan target = external:<url> ----
 * 命中规则后在信令线程同步 POST 呼叫上下文，由外部应用决定下一步路由。
 * target_out 为空表示外部未给路由 → 调用方应拒呼（避免误路由）。
 * 返回 NSBC_OK 时 target_out/dst_out 有效；NSBC_ERR 表示拒绝或咨询失败。 */
int dp_ext_http_resolve(const char *url_in, const char *caller, const char *dest,
                        const char *profile,
                        char *target_out, size_t tcap,
                        char *dst_out, size_t dcap,
                        char *cause_out, size_t ccap);

/* ---- 运行时统计 / 管理（MI 风格：ESL api ext_http stats 也可查） ---- */
typedef struct dp_ext_http_stat {
    uint64_t hit;        /* 缓存命中（零延迟决策） */
    uint64_t miss;       /* 缓存未命中 */
    uint64_t prefetch;   /* skip 模式异步预热次数 */
    uint64_t wait;       /* wait 模式挂起次数 */
    uint64_t fail;       /* HTTP 失败/非 2xx */
    uint64_t resume;     /* 续跑 app_chain 次数 */
    uint64_t resume_gone;/* 结果回来时呼叫已消失 */
    uint64_t enq_drop;   /* 入队失败（内存/队列） */
    uint64_t resolve;      /* target=external 同步咨询成功次数 */
    uint64_t resolve_hit;  /* 同步咨询命中缓存（零网络） */
    uint64_t resolve_fail; /* 同步咨询失败（超时/非 2xx）→ 拒呼 */
    int64_t  cache_used; /* 当前有效缓存条数 */
    int64_t  cache_size; /* 缓存槽位总数 */
    char     url[256];   /* 当前全局默认 URL（含运行时覆盖） */
    int      enabled;
    int      wait_mode;
} dp_ext_http_stat_t;

void dp_ext_http_stats(dp_ext_http_stat_t *out);

/* 清空决策缓存（返回清掉的条数） */
int  dp_ext_http_flush(void);

/* 运行时覆盖全局默认 URL（进程内生效，不落盘；传空串恢复 config 值） */
int  dp_ext_http_override_url(const char *url);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_DP_EXT_HTTP_H */
