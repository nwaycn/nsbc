/* ext_http_commands.c — 外置路由决策的运行时管理命令（MI 风格）
 *
 * 相当于 OpenSIPS MI / Kamailio RPC 的最小等价物：通过既有 OAM 命令通道
 * （nsbc_cli / ESL `api ...` / control.sock）在线查看与干预，无需改配置重启。
 *
 * 用法：
 *   ext_http stats                    只读：命中/未命中/失败/续跑/缓存占用
 *   ext_http show                     同 stats（别名，便于记忆）
 *   ext_http flush                    清空决策缓存（L2）
 *   ext_http url http://10.0.0.9/route 运行时覆盖全局默认 URL（L2）
 *   ext_http url off                  恢复 config 里的 dialplan.ext_http.url（L2）
 */

#include "cmd_registry.h"
#include "dp_ext_http.h"
#include "log.h"
#include "nsbc_common.h"

#include <stdio.h>
#include <string.h>

static void ext_stat_printf(cmd_ctx_t *c, const dp_ext_http_stat_t *s)
{
    uint64_t total = s->hit + s->miss;
    unsigned long hit_pct = total ? (unsigned long)(s->hit * 100 / total) : 0;

    c->io_printf(c->io_ud, "enabled     : %d\n", s->enabled);
    c->io_printf(c->io_ud, "url         : %s\n", s->url[0] ? s->url : "(none)");
    c->io_printf(c->io_ud, "on_miss     : %s\n", s->wait_mode ? "wait" : "skip");
    c->io_printf(c->io_ud, "cache       : %lld/%lld used\n",
                 (long long)s->cache_used, (long long)s->cache_size);
    c->io_printf(c->io_ud, "hit         : %llu (%lu%%)\n",
                 (unsigned long long)s->hit, hit_pct);
    c->io_printf(c->io_ud, "miss        : %llu\n", (unsigned long long)s->miss);
    c->io_printf(c->io_ud, "prefetch    : %llu\n", (unsigned long long)s->prefetch);
    c->io_printf(c->io_ud, "wait        : %llu\n", (unsigned long long)s->wait);
    c->io_printf(c->io_ud, "resume      : %llu (gone=%llu)\n",
                 (unsigned long long)s->resume,
                 (unsigned long long)s->resume_gone);
    c->io_printf(c->io_ud, "http_fail   : %llu\n", (unsigned long long)s->fail);
    c->io_printf(c->io_ud, "enqueue_drop: %llu\n", (unsigned long long)s->enq_drop);
    c->io_printf(c->io_ud, "resolve     : %llu (cache_hit=%llu fail=%llu)\n",
                 (unsigned long long)s->resolve,
                 (unsigned long long)s->resolve_hit,
                 (unsigned long long)s->resolve_fail);
}

static int cmd_ext_http(cmd_ctx_t *c, int argc, char **argv, void *ud)
{
    (void)ud;
    if (!c || !c->io_printf) return NSBC_INVAL;

    const char *sub = (argc >= 2 && argv && argv[1]) ? argv[1] : "stats";

    if (strcmp(sub, "stats") == 0 || strcmp(sub, "show") == 0) {
        dp_ext_http_stat_t s;
        dp_ext_http_stats(&s);
        ext_stat_printf(c, &s);
        return NSBC_OK;
    }

    /* 以下为写操作：要求 L2 已二次授权 */
    if (c->authed_level < CMD_L2_ADMIN && !c->l2_confirmed) {
        c->io_printf(c->io_ud, "-ERR permission denied (requires admin)\n");
        return NSBC_PERM_DENIED;
    }

    if (strcmp(sub, "flush") == 0) {
        int n = dp_ext_http_flush();
        c->io_printf(c->io_ud, "+OK flushed %d entries\n", n);
        return NSBC_OK;
    }

    if (strcmp(sub, "url") == 0) {
        const char *u = (argc >= 3 && argv && argv[2]) ? argv[2] : NULL;
        if (!u) {
            c->io_printf(c->io_ud,
                         "-ERR usage: ext_http url <http://host/path|off>\n");
            return NSBC_INVAL;
        }
        if (strcmp(u, "off") == 0 || strcmp(u, "none") == 0) u = "";
        int rc = dp_ext_http_override_url(u);
        if (rc != NSBC_OK) {
            c->io_printf(c->io_ud, "-ERR invalid url (need http:// or https://)\n");
            return rc;
        }
        c->io_printf(c->io_ud, "+OK url=%s\n", u[0] ? u : "(disabled)");
        return NSBC_OK;
    }

    c->io_printf(c->io_ud,
                 "-ERR usage: ext_http stats|show|flush|url <http://...|off>\n");
    return NSBC_INVAL;
}

void ext_http_commands_register(cmd_reg_t *reg)
{
    if (!reg) return;
    cmd_desc_t d;
    memset(&d, 0, sizeof(d));
    snprintf(d.name, sizeof(d.name), "ext_http");
    snprintf(d.help, sizeof(d.help),
             "外置路由决策管理: stats | flush | url <http://...|off>");
    snprintf(d.group, sizeof(d.group), "dialplan");
    d.level = CMD_L2_ADMIN;
    d.fn    = cmd_ext_http;
    int rc = cmd_register(reg, &d);
    if (rc != NSBC_OK)
        llog(LOG_WARN, "ext_http", "cmd_register('ext_http') rc=%d", rc);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
