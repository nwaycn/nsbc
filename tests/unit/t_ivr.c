/* ============================================================================
 * Unit test: IVR menu reload JSON parser + profile lookup
 * Coverage:
 *   1. jstr key 精确匹配（"act" 不应匹配 "action"）
 *   2. jstr 转义引号还原（"name":"a\"b" → 输出 a"b）
 *   3. jarray_at 空数组 [] 返回 NULL（非 len=0 伪指针）
 *   4. jarray_at 越界终止（不存在的 index 返回 NULL）
 *   5. jint 默认值（缺失 key 返回 defaultValue）
 *   6. ivr_reload_json upsert 后 ivr_profile_find 可查到
 *   7. ivr_menus_reload_json 全量替换（先清空旧表再填充）
 *   8. reload 并发 — 多线程同时查 profile + reload（rwlock 不阻塞读）
 * Build:  make check  (tests/unit/t_ivr.c 自动编入)
 * ========================================================================== */

#include "ivr.h"
#include "nsbc_common.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* ---- 测试 1: jstr key 精确匹配 ----
 * 旧 jstr 如果只做 strstr("act") 会匹配 "action" 的 "act" 前缀。
 * 正确行为：key 后必须紧跟 " 才算匹配。 */
static void test_jstr_key_precision(void)
{
    /* 模拟 IVR nodes_json: { "action":"hangup", "name":"act" }
     * 搜 "act" 只应匹配 "name":"act" 那个 value，不应匹配
     * "action":"hangup" 里的 act 子串。 */
    char buf[128] = "{\"action\":\"hangup\",\"name\":\"act\"}";
    char out[32] = {0};
    int rc = jstr(buf, "act", out, sizeof(out));
    /* jstr 找不到 "act" 作为完整 key（只有 "action" 和 "name"），返回 -1 */
    assert(rc != 0);
    assert(out[0] == '\0');

    /* 搜 "action" — 应该能匹配 */
    rc = jstr(buf, "action", out, sizeof(out));
    assert(rc == 0);
    assert(strcmp(out, "hangup") == 0);

    puts("  [PASS] jstr key 精确匹配: 'act' 不会误命中 'action'");
}

/* ---- 测试 2: jstr 转义引号还原 ----
 * Rust serde_json 会把 "name":"a\"b" 序列化为 nodes_json 中的转义序列。
 * jstr 必须正确还原为 a"b。 */
static void test_jstr_escaped_quotes(void)
{
    /* 原始 JSON 中的 \" 在 Rust→C JSON 帧传输时保持原样 */
    char buf[256] = "{\"name\":\"a\\\"b\\\"c\"}";
    char out[64] = {0};
    int rc = jstr(buf, "name", out, sizeof(out));
    assert(rc == 0);
    assert(strcmp(out, "a\"b\"c") == 0);

    /* 值内含多个转义引号 */
    char buf2[256] = "{\"prompt\":\"hello \\\"world\\\"!\"}";
    char out2[64] = {0};
    rc = jstr(buf2, "prompt", out2, sizeof(out2));
    assert(rc == 0);
    assert(strcmp(out2, "hello \"world\"!") == 0);

    puts("  [PASS] jstr 转义引号还原: a\\\"b\\\"c → a\"b\"c");
}

/* ---- 测试 3: jarray_at 空数组防御 ---- */
static void test_jarray_at_empty(void)
{
    size_t len = 0;
    const char *r = jarray_at("[]", 0, &len);
    assert(r == NULL);  /* 不是伪指针（非 NULL 但 len=0） */
    assert(len == 0);

    /* 有一个元素 —— idx=0 返回第一个元素，idx=1 返回 NULL */
    r = jarray_at("[{\"a\":1}]", 0, &len);
    assert(r != NULL);
    assert(len > 0);
    r = jarray_at("[{\"a\":1}]", 1, &len);
    assert(r == NULL);

    /* 空字符串 —— 返回 NULL */
    r = jarray_at("", 0, &len);
    assert(r == NULL);

    puts("  [PASS] jarray_at 边界: 空数组/越界/空串 → 正确返回 NULL");
}

/* ---- 测试 4: jint 默认值 ---- */
static void test_jint_default(void)
{
    /* key 存在且有值 */
    assert(jint("{\"timeout\":30}", "timeout", 5) == 30);
    /* key 不存在 → 返回 defaultValue */
    assert(jint("{\"other\":1}", "timeout", 5) == 5);
    /* 空 JSON → 返回 defaultValue */
    assert(jint("{}", "timeout", 10) == 10);
    /* 空字符串 → 返回 defaultValue */
    assert(jint("", "timeout", 99) == 99);

    /* 前端 JSON.stringify 写裸数字；旧实现只认字符串 → 全部回落默认值。
     * 现在两种形式都必须能读到（紧随其后的字符串 key 不能被当成值）。 */
    assert(jint("{\"a\":5,\"b\":\"x\"}", "a", 0) == 5);
    assert(jint("{\"a\":0,\"b\":\"x\"}", "a", 9) == 0);
    assert(jint("{\"a\":\"7\"}", "a", 0) == 7);
    assert(jint("{\"retries\":3,\"choices\":[]}", "retries", 5) == 3);
    assert(jint("{\"x\":true}", "x", 4) == 4);

    puts("  [PASS] jint 默认值: 缺失 key → defaultValue；裸数字/字符串数字都能读");
}

/* ---- 测试 5: reload + lookup ---- */
static void test_reload_and_lookup(void)
{
    /* 构造一个最小可用的 nodes_json（IVR 菜单节点树） */
    const char *nodes =
        "[{\"id\":\"main\",\"act\":\"hangup\"}]";

    int rc = ivr_reload_json("test_menu", "default", nodes, "main");
    assert(rc == NSBC_OK);

    /* ivr_profile_find 应该能查到 */
    const ivr_profile_t *p = ivr_profile_find("test_menu", "default");
    assert(p != NULL);
    assert(strcmp(p->name, "test_menu") == 0);
    assert(p->n_nodes >= 1);

    /* tenant 过滤 —— 传不同 tenant 应返回 NULL */
    p = ivr_profile_find("test_menu", "other_tenant");
    assert(p == NULL);

    /* 传 NULL tenant 应返回第一条匹配（兼容旧调用方） */
    p = ivr_profile_find("test_menu", NULL);
    assert(p != NULL);

    /* 不存在的名字 → NULL */
    p = ivr_profile_find("nonexist", "default");
    assert(p == NULL);

    puts("  [PASS] ivr_reload_json + ivr_profile_find: upsert 后可查到");
}

/* ---- 测试 6: 全量替换（reload 前清空旧表）---- */
static void test_full_reload_clear(void)
{
    /* 先 reload 一条 */
    ivr_reload_json("menu_a", "default", "[{\"id\":\"a\",\"act\":\"play\"}]", "a");
    assert(ivr_profile_find("menu_a", "default") != NULL);

    /* 构造 JSON 数组全量 reload —— 只含 menu_b，menu_a 应消失 */
    const char *full_json =
        "[{\"name\":\"menu_b\",\"tenant_id\":1,\"nodes_json\":\"[{\\\"id\\\":\\\"b\\\"}]\"}]";

    int rc = ivr_menus_reload_json(full_json, NULL, 0);
    assert(rc == NSBC_OK);

    /* menu_a 应该被清空 */
    assert(ivr_profile_find("menu_a", "default") == NULL);
    /* menu_b 应该存在（但 tenant 可能是 "1" 不是 "default"） */
    /* 注意：ivr_menus_reload_json 里 tenant 是从 tenant_id 转字符串的，
     * 所以 menu_b 的 tenant 是 "1"，不是 "default" */
    const ivr_profile_t *p = ivr_profile_find("menu_b", "1");
    assert(p != NULL);

    puts("  [PASS] ivr_menus_reload_json 全量替换: 旧菜单清空 + 新菜单填充");
}

/* ---- 测试 7: 并发读 + reload（rwlock 不阻塞读）---- */
static volatile int g_concurrent_pass = 1;
static void *reader_thread(void *arg)
{
    (void)arg;
    int iterations = 10000;
    for (int i = 0; i < iterations; ++i) {
        const ivr_profile_t *p = ivr_profile_find("menu_b", "1");
        /* reload 之间短暂的空窗期可能返回 NULL —— 这是可接受的降级。
         * 我们只验证不会 crash，不验证每次都能查到。 */
        if (p && strcmp(p->name, "menu_b") != 0) {
            g_concurrent_pass = 0;
            break;
        }
    }
    return NULL;
}

static void *reloader_thread(void *arg)
{
    (void)arg;
    int iterations = 50;
    for (int i = 0; i < iterations; ++i) {
        const char *full_json =
            "[{\"name\":\"menu_b\",\"tenant_id\":1,\"nodes_json\":\"[{\\\"id\\\":\\\"b\\\"}]\"}]";
        ivr_menus_reload_json(full_json, NULL, 0);
    }
    return NULL;
}

static void test_concurrent_reload_read(void)
{
    pthread_t readers[4], reloader;
    for (int i = 0; i < 4; ++i)
        pthread_create(&readers[i], NULL, reader_thread, NULL);
    pthread_create(&reloader, NULL, reloader_thread, NULL);

    for (int i = 0; i < 4; ++i)
        pthread_join(readers[i], NULL);
    pthread_join(reloader, NULL);

    assert(g_concurrent_pass);
    puts("  [PASS] 并发 4 reader + 1 reload: rwlock 读零阻塞，无 crash");
}

/* ---- 测试 8: 收号节点（collect，多级菜单“请输入分机号”）----
 * 覆盖：type=collect 字段解析、满位自动转接、结束键、位数不足重试、
 *       停顿（位间超时）转接、以及从上级菜单 submenu 跳到收号节点。 */
static int  g_xfer_calls;
static int  g_xfer_ringback = -1;
static char g_xfer_target[64];
static int t_transfer(void *ud, void *call_key, const char *target, int ringback)
{
    (void)ud; (void)call_key;
    g_xfer_calls++;
    g_xfer_ringback = ringback;
    snprintf(g_xfer_target, sizeof(g_xfer_target), "%s", target);
    return NSBC_OK;
}
static int t_hangup(void *ud, void *call_key) { (void)ud; (void)call_key; return NSBC_OK; }

/* ---- 测试 9: 收号提示音 / HTTP 结果回填 / 转接失败处理 ----
 * 覆盖：新字段解析（collect_prompt / collect_http_prompt / collect_hangup_prompt /
 *       collect_ringback / fail_prompt / fail_goto / next_node）、放音后再转接
 *       （pend 状态机）、ivr_on_http_result、转接失败放音挂机 / 失败跳回菜单、
 *       HTTP 查询后进入菜单节点。 */
static char g_play_clip[128];
static int t_play(void *ud, void *call_key, const char *clip, int loop)
{
    (void)ud; (void)call_key; (void)loop;
    snprintf(g_play_clip, sizeof(g_play_clip), "%s", clip ? clip : "");
    return NSBC_OK;
}

static void test_collect_finish_extras(void)
{
    const char *nodes =
        "[{\"name\":\"root\",\"type\":\"menu\",\"prompt\":\"\","
         "\"choices\":[{\"key\":\"9\",\"act\":\"submenu\",\"arg\":\"ext\"}],"
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}},"
         "{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"ivr/ask_ext.wav\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"8\","
         "\"collect_prompt\":\"ivr/connecting.wav\","
         "\"collect_fail_prompt\":\"ivr/fail.wav\","
         "\"collect_fail_goto\":\"root\","
         "\"collect_ringback\":0,"
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";

    assert(ivr_reload_json("collect_extras", "default", nodes, "root") == NSBC_OK);
    const ivr_profile_t *p = ivr_profile_find("collect_extras", "default");
    assert(p != NULL && p->n_nodes == 2);
    const ivr_node_t *n = &p->nodes[1];
    assert(strcmp(n->collect_prompt, "ivr/connecting.wav") == 0);
    assert(strcmp(n->collect_fail_prompt, "ivr/fail.wav") == 0);
    assert(strcmp(n->collect_fail_goto, "root") == 0);
    assert(n->collect_ringback == 0);
    assert(n->collect_next_node[0] == '\0');

    ivr_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.play     = t_play;
    ops.transfer = t_transfer;
    ops.hangup   = t_hangup;
    ivr_action_t act;
    ivr_sess_t *s = NULL;

    /* 1) 收号完成 → 先放 collect_prompt，播完再输出 TRANSFER */
    memset(&act, 0, sizeof(act));
    g_play_clip[0] = '\0';
    assert(ivr_session_start(p, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_prompt_end(s, &act) == 0);          /* 节点提示音播完 → arm */
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);           /* 收号完成：先放音 */
    assert(strcmp(g_play_clip, "ivr/connecting.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);
    assert(act.act == IVR_ACT_TRANSFER);
    assert(strcmp(act.arg, "81") == 0);
    assert(act.no_ringback == 1);                     /* collect_ringback=0 → 不放 */
    ivr_session_end(s);
    s = NULL;

    /* 2) 转接失败：放失败提示音 → 播完进 root 菜单（fail_goto 生效） */
    assert(ivr_on_transfer_fail(NULL, &act) < 0);     /* NULL 防御 */
    assert(ivr_session_start(p, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    (void)ivr_on_prompt_end(s, &act);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);          /* 结束提示音播完 → TRANSFER */
    g_play_clip[0] = '\0';
    assert(ivr_on_transfer_fail(s, &act) == 0);       /* 失败提示音已启动 */
    assert(strcmp(g_play_clip, "ivr/fail.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 0);          /* 播完 → 进入 root 菜单 */
    assert(ivr_digits(s)[0] == '\0');                 /* 已回到菜单，缓冲清空 */
    assert(ivr_on_dtmf(s, '9', &act) == 0);           /* root 的 9 → 收号节点 ext */
    ivr_session_end(s);
    s = NULL;

    /* 3) HTTP 查询结果回填：响应体 → 转响应体；空 → 转兜底 prefix+号码 */
    const char *http_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"8\","
         "\"collect_finish\":\"http_transfer\","
         "\"collect_http_url\":\"http://10.0.0.5/lookup?ext={digits}\","
         "\"collect_http_prompt\":\"ivr/looking_up.wav\","
         "\"collect_prompt\":\"ivr/connecting.wav\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_http_res", "default", http_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *ph = ivr_profile_find("collect_http_res", "default");
    assert(ph != NULL);
    assert(ph->nodes[0].collect_ringback == 1);       /* 缺省：转接放回铃音 */
    assert(strcmp(ph->nodes[0].collect_http_prompt, "ivr/looking_up.wav") == 0);

    /* HTTP 查询后转接用独立的 collect_http_prompt，而不是转接前的 collect_prompt */
    memset(&act, 0, sizeof(act));
    g_play_clip[0] = '\0';
    assert(ivr_session_start(ph, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);           /* 先放 HTTP 查询前提示音 */
    assert(strcmp(g_play_clip, "ivr/looking_up.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY);
    assert(ivr_on_http_result(s, "1000", &act) == 1);
    assert(act.act == IVR_ACT_TRANSFER && strcmp(act.arg, "1000") == 0);
    assert(act.no_ringback == 0);
    ivr_session_end(s);
    s = NULL;

    /* 老配置只有 collect_prompt（没有 collect_http_prompt）→ 回落到它 */
    const char *compat_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"8\","
         "\"collect_finish\":\"http_transfer\","
         "\"collect_http_url\":\"http://10.0.0.5/lookup?ext={digits}\","
         "\"collect_prompt\":\"ivr/connecting.wav\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_http_compat", "default", compat_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *pc = ivr_profile_find("collect_http_compat", "default");
    assert(pc != NULL);

    memset(&act, 0, sizeof(act));
    g_play_clip[0] = '\0';
    assert(ivr_session_start(pc, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);
    assert(strcmp(g_play_clip, "ivr/connecting.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY);
    assert(ivr_on_http_result(s, "", &act) == 1);     /* 空响应 → 兜底 812 */
    assert(act.act == IVR_ACT_TRANSFER && strcmp(act.arg, "812") == 0);
    ivr_session_end(s);
    s = NULL;

    /* 3b) http_notify：先放挂断提示音，响应体即使非空也必须挂断（只做通知） */
    const char *notify_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"\","
         "\"collect_finish\":\"http_notify\","
         "\"collect_http_url\":\"http://10.0.0.5/notify?ext={digits}\","
         "\"collect_hangup_prompt\":\"ivr/bye.wav\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_notify_res", "default", notify_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *pn = ivr_profile_find("collect_notify_res", "default");
    assert(pn != NULL);
    assert(strcmp(pn->nodes[0].collect_hangup_prompt, "ivr/bye.wav") == 0);

    memset(&act, 0, sizeof(act));
    g_play_clip[0] = '\0';
    assert(ivr_session_start(pn, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);           /* 先放挂断提示音 */
    assert(strcmp(g_play_clip, "ivr/bye.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY && act.arg[0] == '\0');
    assert(ivr_on_http_result(s, "OK", &act) == 1);
    assert(act.act == IVR_ACT_HANGUP);
    ivr_session_end(s);
    s = NULL;

    /* 4) HTTP 查询后进入菜单（http_menu）：结果回调返回 0 并进目标节点 */
    const char *menu_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"\","
         "\"collect_finish\":\"http_menu\","
         "\"collect_http_url\":\"http://10.0.0.5/notify?ext={digits}\","
         "\"collect_http_prompt\":\"ivr/menu_lookup.wav\","
         "\"collect_next_node\":\"next\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}},"
         "{\"name\":\"next\",\"type\":\"menu\",\"prompt\":\"ivr/next.wav\","
         "\"choices\":[{\"key\":\"1\",\"act\":\"transfer\",\"arg\":\"2000\"}],"
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_http_menu", "default", menu_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *pm = ivr_profile_find("collect_http_menu", "default");
    assert(pm != NULL && pm->n_nodes == 2);
    assert(pm->nodes[0].collect_finish == 3);
    assert(strcmp(pm->nodes[0].collect_next_node, "next") == 0);

    memset(&act, 0, sizeof(act));
    g_play_clip[0] = '\0';
    assert(ivr_session_start(pm, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);           /* 先放 HTTP 查询前提示音 */
    assert(strcmp(g_play_clip, "ivr/menu_lookup.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY);
    assert(ivr_on_http_result(s, "", &act) == 0);      /* 进入 next：放提示音 */
    assert(strcmp(g_play_clip, "ivr/next.wav") == 0);
    assert(ivr_on_prompt_end(s, &act) == 0);
    assert(ivr_on_dtmf(s, '1', &act) == 1);            /* next 的 1 → 转 2000 */
    assert(act.act == IVR_ACT_TRANSFER && strcmp(act.arg, "2000") == 0);
    ivr_session_end(s);

    puts("  [PASS] collect 完成动作: 结束提示音/HTTP 回填/失败处理/进菜单 均正确");
}

static void test_collect_node(void)
{
    const char *nodes =
        "[{\"name\":\"root\",\"type\":\"menu\",\"prompt\":\"\","
         "\"choices\":[{\"key\":\"1\",\"act\":\"submenu\",\"arg\":\"ext\"}],"
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}},"
         "{\"name\":\"ext\",\"type\":\"collect\",\"parent\":\"root\","
         "\"prompt\":\"ivr/ask_ext.wav\","
         "\"collect_min_digits\":2,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"8\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"play\",\"arg\":\"ivr/invalid.wav\"}}]";

    assert(ivr_reload_json("collect_menu", "default", nodes, "root") == NSBC_OK);
    const ivr_profile_t *p = ivr_profile_find("collect_menu", "default");
    assert(p != NULL && p->n_nodes == 2);
    const ivr_node_t *n = &p->nodes[1];
    assert(strcmp(n->name, "ext") == 0);
    assert(n->kind == IVR_KIND_COLLECT);
    assert(n->collect_min_digits == 2);
    assert(n->collect_max_digits == 4);
    assert(n->collect_terminator == '#');
    assert(strcmp(n->collect_prefix, "8") == 0);

    ivr_ops_t ops;
    memset(&ops, 0, sizeof(ops));
    ops.transfer = t_transfer;
    ops.hangup   = t_hangup;
    ivr_action_t act;
    ivr_sess_t *s = NULL;

    /* 1) 上级菜单按 1 → 子菜单 ext，再输入 123#（结束键）→ 转 8123 */
    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(p, "root", (void *)&g_xfer_calls, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);          /* submenu → ext */
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '3', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 1);
    assert(act.act == IVR_ACT_TRANSFER);
    assert(strcmp(act.arg, "8123") == 0);
    ivr_session_end(s);
    s = NULL;

    /* 2) 满位（4 位）自动转接 */
    g_xfer_calls = 0; g_xfer_target[0] = '\0';
    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(p, "ext", (void *)&g_xfer_target, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '3', &act) == 0);
    assert(ivr_on_dtmf(s, '4', &act) == 1);
    assert(strcmp(act.arg, "81234") == 0);
    assert(ivr_exec_action(s, &act) == NSBC_OK);
    assert(g_xfer_calls == 1 && strcmp(g_xfer_target, "81234") == 0);
    assert(g_xfer_ringback == 1);                    /* 缺省：转接放回铃音 */
    ivr_session_end(s);
    s = NULL;

    /* 3) 结束键位数不足 → 无效重试（缓冲清空，不终态） */
    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(p, "ext", (void *)&act, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '9', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 0);
    assert(strcmp(ivr_digits(s), "") == 0);
    assert(ivr_on_dtmf(s, '7', &act) == 0);
    assert(ivr_on_dtmf(s, '8', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 1);
    assert(strcmp(act.arg, "878") == 0);
    ivr_session_end(s);
    s = NULL;

    /* 4) 位间超时（停顿）且位数已达最小值 → 转接 */
    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(p, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_timeout(s, &act) == 1);
    assert(act.act == IVR_ACT_TRANSFER);
    assert(strcmp(act.arg, "812") == 0);
    ivr_session_end(s);

    /* 5) 收号完成动作 = HTTP 查询后转接：产出 HTTP_QUERY + 兜底号码 */
    const char *http_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"8\","
         "\"collect_finish\":\"http_transfer\","
         "\"collect_http_url\":\"http://10.0.0.5/lookup?ext={digits}\","
         "\"collect_http_insecure\":1,"
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_http", "default", http_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *ph = ivr_profile_find("collect_http", "default");
    assert(ph != NULL && ph->n_nodes == 1);
    assert(ph->nodes[0].collect_finish == 1);
    assert(ph->nodes[0].collect_http_insecure == 1);
    assert(strstr(ph->nodes[0].collect_http_url, "{digits}") != NULL);

    s = NULL;
    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(ph, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '9', &act) == 0);
    assert(ivr_on_dtmf(s, '8', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY);
    assert(strcmp(act.arg, "898") == 0);              /* 兜底号码 */
    assert(strstr(act.url, "{digits}") != NULL);      /* 占位由 glue 替换 */
    assert(act.insecure == 1);                        /* https 自签证书标记 */
    ivr_session_end(s);
    s = NULL;

    /* 6) http_notify：纯通知，不保留兜底号码 */
    const char *notify_nodes =
        "[{\"name\":\"ext\",\"type\":\"collect\",\"prompt\":\"\","
         "\"collect_min_digits\":1,\"collect_max_digits\":4,"
         "\"collect_terminator\":\"#\",\"collect_prefix\":\"\","
         "\"collect_finish\":\"http_notify\","
         "\"collect_http_url\":\"http://10.0.0.5/notify?ext={digits}\","
         "\"timeout_action\":{\"act\":\"hangup\",\"arg\":\"\"},"
         "\"invalid_action\":{\"act\":\"hangup\",\"arg\":\"\"}}]";
    assert(ivr_reload_json("collect_notify", "default", notify_nodes, "ext") == NSBC_OK);
    const ivr_profile_t *pn = ivr_profile_find("collect_notify", "default");
    assert(pn != NULL && pn->nodes[0].collect_finish == 2);

    memset(&act, 0, sizeof(act));
    assert(ivr_session_start(pn, "ext", (void *)&ops, &ops, &s) == NSBC_OK);
    assert(ivr_on_dtmf(s, '1', &act) == 0);
    assert(ivr_on_dtmf(s, '2', &act) == 0);
    assert(ivr_on_dtmf(s, '#', &act) == 1);
    assert(act.act == IVR_ACT_HTTP_QUERY);
    assert(act.arg[0] == '\0');                       /* 无兜底 → 查询后挂断 */
    ivr_session_end(s);

    puts("  [PASS] collect 收号节点: 解析/满位/结束键/位数不足/停顿 均正确");
}

int main(void)
{
    puts("=== IVR module unit tests ===");
    test_jstr_key_precision();
    test_jstr_escaped_quotes();
    test_jarray_at_empty();
    test_jint_default();
    test_reload_and_lookup();
    test_full_reload_clear();
    test_concurrent_reload_read();
    test_collect_node();
    test_collect_finish_extras();
    puts("ALL ivr tests PASSED\n");
    return 0;
}
