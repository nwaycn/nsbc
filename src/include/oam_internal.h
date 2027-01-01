#ifndef NSBC_OAM_INTERNAL_H
#define NSBC_OAM_INTERNAL_H

/* oam 层内部装配接口（模块 start/stop 调用），不对 mod 层暴露 */
#include "app_ctx.h"
#include "cmd_registry.h"

int obs_metrics_start(nsbc_ctx_t *ctx);
void obs_metrics_stop(nsbc_ctx_t *ctx);

int obs_control_start(nsbc_ctx_t *ctx);
void obs_control_stop(nsbc_ctx_t *ctx);

/* OAM 配置/模块变更管理互斥锁（递归锁，同线程嵌套安全）。
 * 串行化 mod.load/unload/reload、config.set/rollback/reload、各 *.reload，
 * 防止慢命令 worker 化后跨连接并发改配置表/transport/模块。
 * 调用方必须确保只在 worker 上下文调用（对应命令均已在 is_slow_cmd）。 */
void obs_control_admin_lock(void);
void obs_control_admin_unlock(void);

/* 命令注册组：oam 模块 start 时一次性调，填 cmd_registry */
void reload_commands_register(cmd_reg_t *reg);
void call_commands_register(cmd_reg_t *reg, nsbc_ctx_t *ctx);

#endif

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
