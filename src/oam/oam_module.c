/* oam 层模块描述符：Prometheus exporter + 实时控制接口（REQ-OAM-002/004）。
 * init 创建 cmd_reg（security/billing 等模块 init 阶段就依赖它注册命令），
 * start 绑定端口/套接字。
 * 热加载边界（REQ-OAM-003）：仅 metrics_bind 支持先开后关。 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "module.h"
#include "obs.h"
#include "oam_internal.h"
#include "uDS_client.h"
#include "esl.h"
#include "cmd_registry.h"
#include "playback_engine.h"
#include "vad_engine.h"
#include "log.h"
#include "cfg_sync.h"     /* P0: 启动时从 nsbc-web DB 拉全量配置 */
#include "cfg.h"

#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <stdlib.h>

/* ESL 密码与配置串静态缓冲：esl_start 内部会拷贝，password 持久存于 s_esl_pw_buf */
static char s_esl_pw_buf[256];
static char s_esl_uds_buf[512];
static char s_esl_tcp_buf[128];
static char s_esl_allow_buf[1024];

/* P2-10 cfg_sync_on_startup 后台化状态（joinable 线程 + 可中断停止标志） */
static pthread_t s_cfg_sync_th;
static volatile int s_cfg_sync_running = 0;
static volatile int s_cfg_sync_stop = 1;

/* 密码读取优先级：
 *   1) 环境变量 NSBC_ESL_PASSWORD（非空直接用）；
 *   2) cfg_get_secret（file:/enc: 或允许的 plain: 前缀）成功且非空；
 *   3) cfg_get_str 原始串：裸口令原样使用，plain: 跳过前 6 字符；
 *      file:/enc: 走到这里说明 cfg_get_secret 已失败 → 打 WARN 视为未配密码（TCP 不启动）。
 * 绝不写死密码。 */
static void load_esl_password(struct nsbc_ctx *ctx)
{
    char pwbuf[256];
    s_esl_pw_buf[0] = '\0';
    memset(pwbuf, 0, sizeof(pwbuf));

    const char *ep = getenv("NSBC_ESL_PASSWORD");
    if (ep && *ep) {
        snprintf(s_esl_pw_buf, sizeof(s_esl_pw_buf), "%s", ep);
        return;
    }

    if (!ctx || !ctx->cfg) return;

    int src = cfg_get_secret(ctx->cfg, "esl.password", pwbuf, sizeof(pwbuf));
    if (src == NSBC_OK && pwbuf[0] != '\0') {
        snprintf(s_esl_pw_buf, sizeof(s_esl_pw_buf), "%s", pwbuf);
        memset(pwbuf, 0, sizeof(pwbuf));
        return;
    }
    memset(pwbuf, 0, sizeof(pwbuf));

    const char *s = NULL;
    if (cfg_get_str(ctx->cfg, "esl.password", &s, NULL) == NSBC_OK && s && *s) {
        if (strncmp(s, "file:", 5) == 0) {
            llog(LOG_WARN, "oam",
                 "esl.password file: secret read failed (treated as unconfigured password)");
        } else if (strncmp(s, "enc:", 4) == 0) {
            llog(LOG_WARN, "oam",
                 "esl.password enc: decrypt failed (treated as unconfigured password)");
        } else if (strncmp(s, "plain:", 6) == 0) {
            snprintf(s_esl_pw_buf, sizeof(s_esl_pw_buf), "%s", s + 6);
        } else {
            snprintf(s_esl_pw_buf, sizeof(s_esl_pw_buf), "%s", s);
        }
    }
}

/* cfg_sync.c 内 cfg_sync_on_startup 单次 uds_request 超时上限 2s、内部还含不可中断
 * usleep(500ms)，直接在 oam_start 调用最坏阻塞约 25s（P2-10）。
 * 改为后台 joinable 线程：用 cfg_sync_after_reload()（= cfg_pull_all_from_web(0, 0)，单次
 * 无内部 sleep）做同样的 1+10 次尝试，间隔 500ms 拆成 10×50ms 检查停止标志。
 * 关机时 oam_stop 在 uds_client_stop 之前置标志并 pthread_join，最多等当前单次 uds_request
 * 返回（≤2s，web 未启动时 connect 立即拒绝为毫秒级），零关机 UAF。 */
static void *cfg_sync_startup_thread(void *arg)
{
    (void)arg;
    log_thread_attach();

    const int max_retry = 10;
    int ok = 0;
    for (int attempt = 0; attempt <= max_retry; ++attempt) {
        if (__atomic_load_n(&s_cfg_sync_stop, __ATOMIC_ACQUIRE)) break;

        int rc = cfg_sync_after_reload();
        if (rc == NSBC_OK) {
            llog(LOG_NOTICE, "oam",
                 "cfg_sync_on_startup (background): DB tables loaded from web (attempt %d)",
                 attempt + 1);
            ok = 1;
            break;
        }

        if (attempt < max_retry) {
            for (int k = 0; k < 10; ++k) {
                if (__atomic_load_n(&s_cfg_sync_stop, __ATOMIC_ACQUIRE)) break;
                usleep(50 * 1000);
            }
        }
    }

    if (!ok && !__atomic_load_n(&s_cfg_sync_stop, __ATOMIC_ACQUIRE)) {
        llog(LOG_WARN, "oam",
             "cfg_sync_on_startup failed (web not ready yet — DB tables will be synced on next web push or control.sock reload)");
    }

    log_thread_detach();
    return NULL;
}

static void start_cfg_sync_bg(void)
{
    if (__atomic_load_n(&s_cfg_sync_running, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_cfg_sync_stop, 0, __ATOMIC_RELEASE);
    if (pthread_create(&s_cfg_sync_th, NULL, cfg_sync_startup_thread, NULL) == 0) {
        __atomic_store_n(&s_cfg_sync_running, 1, __ATOMIC_RELEASE);
        llog(LOG_INFO, "oam", "cfg_sync_on_startup scheduled in background thread (non-blocking oam_start)");
    } else {
        __atomic_store_n(&s_cfg_sync_stop, 1, __ATOMIC_RELEASE);
        llog(LOG_WARN, "oam", "cfg_sync background pthread_create failed (non-fatal)");
    }
}

static void stop_cfg_sync_bg(void)
{
    if (!__atomic_load_n(&s_cfg_sync_running, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&s_cfg_sync_stop, 1, __ATOMIC_RELEASE);
    pthread_join(s_cfg_sync_th, NULL);
    __atomic_store_n(&s_cfg_sync_running, 0, __ATOMIC_RELEASE);
}

static int oam_init(struct nsbc_ctx *ctx)
{
    /* CCMD 统一注册表：在 init 阶段创建，让 security/billing/playback 等模块
     * init 阶段就能注册命令（oam_start 绑定 socket 是后续事）。
     * obs_control_start 里有幂等检查，不会覆盖 init 创建的 reg。 */
    return obs_cmd_registry_init(ctx);
}

static int oam_start(struct nsbc_ctx *ctx)
{
    int rc;

    /* A4：事件总线上线后再开放给 ha 等同层模块经 ctx 槽上报 */
    ctx->event_fn = obs_event;

    /* === 第 1 批：观测接口先启动（cmd_reg 已在 init 创建好）=== */
    rc = obs_metrics_start(ctx);
    if (rc != NSBC_OK)
        return rc;
    /* 控制套接字失败不致命（容器内可禁用：置空 unix 路径时返回 INVAL） */
    rc = obs_control_start(ctx);
    if (rc != NSBC_OK && rc != NSBC_INVAL)
        return rc;

    /* === 第 2 批：媒体/数据服务 === */
    /* Playback Engine（Phase 3 增量 2026-10-15）：
     * WAV→PCM S16LE→PCMU→RTP 单侧注入引擎。 */
    pb_engine_start();

    /* Data Service：C→Web write-through + L2 ext.ha1 查询。
     * 路径硬编码（不读配置）：与 Web uds_server 默认路径对齐。 */
    rc = uds_client_init("/var/run/nsbc/data.sock");
    if (rc == NSBC_OK) {
        rc = uds_client_start();
        if (rc != NSBC_OK) {
            llog(LOG_WARN, "oam", "uds_client_start failed rc=%d (non-fatal)", rc);
        } else {
            llog(LOG_NOTICE, "oam", "uds client started → /var/run/nsbc/data.sock");

            /* P0: 启动时从 nsbc-web DB 拉全量 enabled 配置表（trunks/dialplan_rules/sip_profiles）。
             * 解决两套 reload 通道互不关联：nsbcd 重启后自动知道 DB 里的 trunk，
             * 不再等 nsbc-web 运行时推 JSON reload。retry 10×500ms 等 data.sock bind。
             * 失败只打 WARN（web 还没起来正常，后续 Rust web 启动后会自动推 reload）。
             * P2-10：原同步 cfg_sync_on_startup() 最坏阻塞 oam_start 约 25s，改为后台线程。 */
            start_cfg_sync_bg();
        }
    } else {
        llog(LOG_WARN, "oam", "uds_client_init failed rc=%d (non-fatal)", rc);
    }

    /* VAD Engine：AI barge-in P0 实时 VAD 引擎。
     * 注册为 media_bug global consumer（无锁热路径），worker 异步推状态变化。 */
    rc = vad_engine_init();
    if (rc != 0) {
        llog(LOG_WARN, "oam", "vad_engine_init failed rc=%d (non-fatal, AI barge-in disabled)", rc);
    } else {
        llog(LOG_NOTICE, "oam", "vad_engine initialized (AI barge-in ready)");
    }

    /* === 第 3 批：ESL Socket（2026-12-31 恢复启用，FreeSWITCH 标准协议） ===
     * 2026-10-20 暂停历史：control.sock 提供全部 OAM 命令能力，Rust 边车（nsbc-web）用
     * data.sock 收事件、control.sock 发命令，故暂停过 esl.sock。
     * 现按配置恢复：默认 UDS /var/run/nsbc/esl.sock（0600 本机 root 免认证）+
     * TCP 127.0.0.1:8021（仅在配置了 esl.password 时监听；未配密码自动跳过 TCP）。 */
    if (ctx) {
        long esl_enabled = 1;
        if (ctx->cfg) {
            (void)cfg_get_int(ctx->cfg, "esl.enabled", &esl_enabled, NULL);
        }

        if (esl_enabled != 0) {
            snprintf(s_esl_uds_buf, sizeof(s_esl_uds_buf), "/var/run/nsbc/esl.sock");
            snprintf(s_esl_tcp_buf, sizeof(s_esl_tcp_buf), "127.0.0.1:8021");
            /* 空 = 由 esl_server 回退内置默认（回环 + RFC1918 + IPv6 回环/ULA/链路本地） */
            s_esl_allow_buf[0] = '\0';
            if (ctx->cfg) {
                /* cfg_get_str 使用 TLS 静态缓冲，每次读取后立即拷贝到独立静态缓冲 */
                const char *us = NULL;
                if (cfg_get_str(ctx->cfg, "esl.uds_path", &us, NULL) == NSBC_OK && us) {
                    snprintf(s_esl_uds_buf, sizeof(s_esl_uds_buf), "%s", us);
                }
                us = NULL;
                if (cfg_get_str(ctx->cfg, "esl.tcp_addr", &us, NULL) == NSBC_OK && us) {
                    snprintf(s_esl_tcp_buf, sizeof(s_esl_tcp_buf), "%s", us);
                }
                us = NULL;
                if (cfg_get_str(ctx->cfg, "esl.allow_ips", &us, NULL) == NSBC_OK && us) {
                    snprintf(s_esl_allow_buf, sizeof(s_esl_allow_buf), "%s", us);
                }
            }

            long max_clients = 64;
            if (ctx->cfg) {
                (void)cfg_get_int(ctx->cfg, "esl.max_clients", &max_clients, NULL);
            }
            if (max_clients <= 0) max_clients = 64;

            load_esl_password(ctx);

            esl_cfg_t ec;
            memset(&ec, 0, sizeof(ec));
            ec.uds_path = s_esl_uds_buf;   /* 空 / "off" / "none" 时 esl_server 内部禁用 */
            ec.tcp_addr = s_esl_tcp_buf;   /* 空 / "off" / "none" 时禁用 */
            ec.max_clients = (int)max_clients;
            ec.password = s_esl_pw_buf[0] ? s_esl_pw_buf : NULL;
            ec.allow_ips = s_esl_allow_buf[0] ? s_esl_allow_buf : NULL;

            if (esl_start(ctx->re, &ec, obs_control_get_cmd_reg()) == NSBC_OK) {
                ctx->esl_event_fire = esl_event_fire;
                esl_bind_event_bus();
                llog(LOG_INFO, "oam", "esl started: uds=%s tcp=%s",
                     s_esl_uds_buf[0] ? s_esl_uds_buf : "(off)",
                     ec.password ? s_esl_tcp_buf : "(disabled: no password)");
            } else {
                ctx->esl_event_fire = NULL;
                llog(LOG_WARN, "oam", "ESL start failed (non-fatal, continuing)");
            }
        } else {
            llog(LOG_INFO, "oam", "ESL disabled by esl.enabled=0");
        }
    }

    obs_event(5, "OAM_STARTED", "metrics, control, playback, uds client, and ESL interface up");
    return NSBC_OK;
}

static void oam_stop(struct nsbc_ctx *ctx)
{
    /* P2-10：先回收后台配置拉取线程，避免停机期间继续 reload 表或访问即将关闭的 uds_client */
    stop_cfg_sync_bg();

    /* ESL Socket：先断事件源并置空 ctx 槽，再解绑总线与停止服务（内部幂等，未启动也安全） */
    if (ctx) ctx->esl_event_fire = NULL;
    esl_unbind_event_bus();
    esl_stop();
    memset(s_esl_pw_buf, 0, sizeof(s_esl_pw_buf));

    /* Playback Engine 优雅停机（先停，避免 VAD stop 时还有在播） */
    pb_engine_stop();

    /* VAD Engine：注销 media_bug consumer + 停 worker + 清状态表 */
    vad_engine_shutdown();

    /* Data Service 优雅停机：flush ring 里剩余的 CDR/注册事件 */
    uds_client_stop();
    uds_client_shutdown();
    llog(LOG_NOTICE, "oam", "uds client stopped");

    obs_control_stop(ctx);
    obs_metrics_stop(ctx);
}

static const char *oam_deps[] = {"signaling"};
NSBC_MOD_CAT(oam, 1, MOD_L_FINAL, MOD_F_REQUIRED, MOD_CAT_OBSERVABILITY, oam_deps, oam_init, oam_start,
         oam_stop, NULL);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
