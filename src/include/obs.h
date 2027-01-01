#ifndef NSBC_OBS_H
#define NSBC_OBS_H

/* OAM 事件总线公共接口（REQ-OAM-004、REQ-OAM-006，P0）
 *
 * 事件总线：<DOMAIN>_<ACTION> 结构化事件，P0 落内存环形缓冲供实时
 * 控制连接查看，P1 扩展订阅推送（WS/SSE/Webhook）。
 *
 * 注意：指标源注册表机制（REQ-OBS-001/003）已在 A3 下沉为 core 框架
 * 设施 metric_reg.h（metric_source_register / metric_render_all），
 * 业务模块自埋点，oam 只保留 exporter；本头不再含注册表 API。
 */
#include <stddef.h>
#include "cmd_registry.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 事件：P0 环形留存最近 OBS_EVENT_RING 条，供 control 接口 tail 查询
 * level: llog 级别（0=EMERG~7=DEBUG），-1=默认 INFO(6)。
 * 帧格式：2026-10-24T13:02:21.170 [INFO] CALL_INCOMING ... */
void obs_event(int level, const char *domain_action, const char *fmt, ...);

/* 取最近事件（最多 max 条），以 "\n" 分隔；返回写出长度 */
int obs_events_tail(char *buf, size_t cap, int max);

/* obs_event 实时旁听钩子（供 ESL 等订阅把 domain_action + 格式化 body 推给外部客户端）。
 * 回调在 obs_event 写环完成之后、g_ev.lock 之外调用；内部持 hook 锁同步调用，
 * 因此 unregister 返回后保证不再有该回调在执行或将被调用（回调内不得重入 obs_event_hook_*）。
 * 回调必须非阻塞、快速返回，绝不能在回调内做 socket I/O。
 * register 返回 NSBC_OK（重复注册幂等返回 NSBC_OK）或 NSBC_INVAL/NSBC_NOSPC。 */
typedef void (*obs_event_hook_fn)(const char *domain_action,
                                  const char *body, size_t body_len, void *ud);
int  obs_event_hook_register(obs_event_hook_fn fn, void *ud);
void obs_event_hook_unregister(obs_event_hook_fn fn, void *ud);

/* REQ-OAM-008 / §8：暴露 cmd_reg 给 ESL/playback/security 等模块注册命令。
 * 返回 NULL 表示 obs_control 未启动或注册表不存在。 */
cmd_reg_t *obs_control_get_cmd_reg(void);

/* 在 init 阶段创建 cmd_registry（让 security/billing 等模块 init 就能注册命令）。
 * obs_control_start 会跳过已创建的 reg（幂等），不会覆盖其他模块已注册的命令。 */
int obs_cmd_registry_init(struct nsbc_ctx *ctx);

#ifdef __cplusplus
}
#endif
#endif

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
