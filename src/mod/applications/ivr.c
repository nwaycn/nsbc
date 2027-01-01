/* IVR 执行器——完整实现（REQ-PBX-IVR-001~006 P0；003/006 P1 骨架）
 *
 * 状态机：进节点→播 prompt（ops.play）→arm 超时→收号匹配 choice：
 *   - 精确命中 → 按 act 分发（SUBMENU 进新节点返回 0；TRANSFER/HANGUP 终态返回 1）
 *   - 前缀命中 → 继续收号（blen 累积，多键匹配链）
 *   - 无任何前缀 → invalid_action（或 retries++ 重播提示）
 *   - 超时 → 首位/位间分支处理，retries 耗尽走 timeout_action
 *
 * Profile 来源：Web DB ivr_menus 表 → sync 模块推送 reload JSON →
 * ivr_reload_json 解析填充 g_ivr_profiles 全局表。
 */
#include "ivr.h"
#include "nsbc_common.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <stdint.h>

/* reload 单条菜单元素（含转义后的 nodes_json）上限：5 级菜单可达几十 KB，
 * 超过 512KB 视为异常配置直接跳过，避免一次 reload 吃掉过多内存。 */
#define IVR_RELOAD_ELEM_MAX (512 * 1024)

/* ------- 全局 Profile 注册表（sync 推送填充）-------
 * 用读写锁分离执行期（ivr_profile_find 每呼叫调用）与 reload（写操作）：
 *   - 呼叫主循环 → pthread_rwlock_rdlock  → 零阻塞读
 *   - Web reload → pthread_rwlock_wrlock → 独占写入
 * 比 pthread_mutex 在并发呼叫场景下减少锁竞争 1-2 个量级。
 */
#define IVR_MAX_PROFILES 64
static ivr_profile_t g_ivr_profiles[IVR_MAX_PROFILES];
static int           g_ivr_nprofiles = 0;
static pthread_rwlock_t g_ivr_lock = PTHREAD_RWLOCK_INITIALIZER;

/* 线程私有环形快照（4 槽惰性分配，线程退出由 TLS 析构释放）：
 * 若在 rdlock 内直接返回 g_ivr_profiles 槽位地址，解锁后并发 reload 改写槽内容
 * 会与读方形成数据竞争/撕裂读；改为锁内拷贝到本线程快照，解锁后写者不影响读者。
 * 会话侧 ivr_session_start 已再深拷贝到会话私有内存，快照只需覆盖单次调用窗口。 */
static pthread_once_t g_ivr_snap_once = PTHREAD_ONCE_INIT;
static pthread_key_t g_ivr_snap_key;
static __thread unsigned g_ivr_snap_rr;

static void ivr_snap_tls_destroy(void *p)
{
    ivr_profile_t **ring = (ivr_profile_t **)p;
    if (!ring) return;
    for (int i = 0; i < 4; ++i) free(ring[i]);
    free(ring);
}

static void ivr_snap_tls_init(void)
{
    pthread_key_create(&g_ivr_snap_key, ivr_snap_tls_destroy);
}

const ivr_profile_t *ivr_profile_find(const char *name, const char *tenant)
{
    if (!name) return NULL;
    pthread_once(&g_ivr_snap_once, ivr_snap_tls_init);
    ivr_profile_t **ring = (ivr_profile_t **)pthread_getspecific(g_ivr_snap_key);
    if (!ring) {
        ring = (ivr_profile_t **)calloc(4, sizeof(*ring));
        if (!ring) return NULL;
        pthread_setspecific(g_ivr_snap_key, ring);
    }
    unsigned idx = g_ivr_snap_rr & 3u;
    g_ivr_snap_rr = (g_ivr_snap_rr + 1u) & 3u;
    if (!ring[idx]) {
        ring[idx] = (ivr_profile_t *)malloc(sizeof(ivr_profile_t));
        if (!ring[idx]) return NULL;
    }
    ivr_profile_t *out = ring[idx];

    pthread_rwlock_rdlock(&g_ivr_lock);
    for (int i = 0; i < g_ivr_nprofiles; ++i) {
        if (strcmp(g_ivr_profiles[i].name, name) == 0) {
            if (!tenant || !tenant[0] || !g_ivr_profiles[i].tenant[0] ||
                strcmp(g_ivr_profiles[i].tenant, tenant) == 0) {
                memcpy(out, &g_ivr_profiles[i], sizeof(*out));
                pthread_rwlock_unlock(&g_ivr_lock);
                return out;
            }
        }
    }
    pthread_rwlock_unlock(&g_ivr_lock);
    return NULL;
}

/* ------- Profile JSON → ivr_profile_t 解析 -------
 *
 * 入口 JSON（nodes_json 字段直接来自 DB，Web 树编辑器维护）：
 *   [{
 *     "name": "main",
 *     "prompt": "welcome.wav",
 *     "initial_timeout_s": 5,
 *     "interdigit_timeout_s": 3,
 *     "max_retries": 3,
 *     "choices": [{"key":"1","act":"submenu","arg":"sales"},
 *                 {"key":"2","act":"transfer","arg":"1000"},
 *                 {"key":"*","act":"hangup","arg":""}],
 *     "timeout_action": {"act":"hangup","arg":""},
 *     "invalid_action": {"act":"play","arg":"invalid.wav"}
 *   }, ...]
 *
 * 用零依赖的极简 JSON 解析：不引 cjson/jsmn，纯 strchr/strtol + 边界检查，
 * 失败则节点留空 + 记 warn，core 能降级跑最小功能。
 */

static ivr_act_t parse_act(const char *s)
{
    if (!s) return IVR_ACT_HANGUP;
    if (strcmp(s, "submenu") == 0 || strcmp(s, "goto") == 0)    return IVR_ACT_SUBMENU;
    /* "collect" = 语义化子菜单：跳到收号节点（type=collect）。
     * 运行期与 submenu 完全一致，只是 UI 上明确表达“请输入分机号”。 */
    if (strcmp(s, "collect") == 0)                             return IVR_ACT_SUBMENU;
    if (strcmp(s, "transfer") == 0 || strcmp(s, "ext") == 0)   return IVR_ACT_TRANSFER;
    if (strcmp(s, "play") == 0 || strcmp(s, "playback") == 0)  return IVR_ACT_PLAY;
    if (strcmp(s, "voicemail") == 0 || strcmp(s, "vm") == 0)   return IVR_ACT_VOICEMAIL;
    if (strcmp(s, "http") == 0 || strcmp(s, "http_query") == 0)return IVR_ACT_HTTP_QUERY;
    if (strcmp(s, "hangup") == 0 || strcmp(s, "bye") == 0)    return IVR_ACT_HANGUP;
    return IVR_ACT_HANGUP;
}

/* act_name(act) helper 暂未被引用（DTMF hook 接进来后加日志时用），
 * 先留 parse_act 反向足够。后续需要再加。 */

/* 从 json 里找 key 的字符串值，返回值起始指针（dst 需预分配）。
 * 格式 "key":"value" —— 支持转义引号。简化版不处理嵌套对象。 */
int jstr(const char *json, const char *key, char *dst, size_t cap)
{
    if (!json || !key || !dst || cap == 0) return -1;
    size_t klen = strlen(key);
    const char *p = json;
    while ((p = strstr(p, "\"")) != NULL) {
        if (strncmp(p + 1, key, klen) == 0 && p[klen + 1] == '\"') {
            const char *colon = strchr(p + klen + 2, ':');
            if (!colon) return -1;
            const char *qv = strchr(colon, '\"');
            if (!qv) return -1;
            qv++;
            size_t n = 0;
            while (*qv && *qv != '\"' && n < cap - 1) {
                if (*qv == '\\' && *(qv + 1)) qv++;
                dst[n++] = *qv++;
            }
            dst[n] = '\0';
            return 0;
        }
        p++;
    }
    return -1;
}

int jint(const char *json, const char *key, int dflt)
{
    if (!json || !key) return dflt;
    size_t klen = strlen(key);
    const char *p = json;
    while ((p = strstr(p, "\"")) != NULL) {
        if (strncmp(p + 1, key, klen) == 0 && p[klen + 1] == '\"') {
            const char *colon = strchr(p + klen + 2, ':');
            if (!colon) return dflt;
            const char *v = colon + 1;
            while (*v == ' ' || *v == '\t') ++v;
            if (*v == '\"') {
                /* 字符串形式的数字："5" */
                char tmp[16];
                int n = 0;
                ++v;
                while (*v && *v != '\"' && n < (int)sizeof(tmp) - 1)
                    tmp[n++] = *v++;
                tmp[n] = '\0';
                char *end = NULL;
                long r = strtol(tmp, &end, 10);
                return (end != tmp) ? (int)r : dflt;
            }
            /* 裸数字：前端 JSON.stringify 写出的 5 / 1 / 0 */
            char *end = NULL;
            long r = strtol(v, &end, 10);
            return (end != v) ? (int)r : dflt;
        }
        p++;
    }
    return dflt;
}

/* 解析 action 对象 {"act":"transfer","arg":"1000","url":""}
 * act_out: 写入解析后的 act 枚举
 * arg_out: 写入 arg 字符串（可选） */
static void jaction(const char *json, ivr_act_t *act_out, char *arg_out, size_t arg_cap)
{
    char act_name[32] = "";
    if (jstr(json, "act", act_name, sizeof(act_name)) == 0)
        *act_out = parse_act(act_name);
    else
        *act_out = IVR_ACT_HANGUP;
    if (arg_out && arg_cap > 0) {
        if (jstr(json, "arg", arg_out, arg_cap) != 0 &&
            jstr(json, "target", arg_out, arg_cap) != 0) {
            arg_out[0] = '\0';
        }
    }
}

/* jarray_at: 从 json 里找第 idx 个数组元素，返回元素起始指针（不含外层 [）+ 长度。
 * 关键：数组元素之间用顶级逗号切分，不是 [ 计数（[{a},{b}] 结构里 [ 只有一个，
 * 但元素有两个）。跟踪 arr_depth([]) + obj_depth({}) + 字符串跳过三重保护。 */
const char *jarray_at(const char *json, int idx, size_t *out_len)
{
    if (!json || !out_len) return NULL;
    const char *p = strchr(json, '[');
    if (!p) return NULL;
    int arr_depth = 0, obj_depth = 0, in_str = 0;
    int cur = -1;
    const char *elem_start = NULL;
    for (const char *q = p; *q; ++q) {
        if (*q == '\\' && in_str) { ++q; continue; }
        if (*q == '"') { in_str = !in_str; continue; }
        if (in_str) continue;
        if (*q == '[') {
            arr_depth++;
            if (arr_depth == 1 && !elem_start) {
                elem_start = q + 1;   /* 跳过顶级 [ */
                cur = 0;              /* 第一个元素就是 cur=0 */
            }
        } else if (*q == ']') {
            if (arr_depth == 1) {
                /* 顶级数组结束 */
                if (elem_start) {
                    size_t elemLen = (size_t)(q - elem_start);
                    /* 空数组 []：elem_start 就在 ] 前面，elemLen==0，视为无元素 */
                    if (elemLen == 0) return NULL;
                    if (idx >= 0 && cur == idx) {
                        *out_len = elemLen;
                        return elem_start;
                    }
                }
                return NULL;  /* 找不到 */
            }
            arr_depth--;
        } else if (*q == '{') {
            obj_depth++;
        } else if (*q == '}') {
            obj_depth--;
        } else if (*q == ',' && arr_depth == 1 && obj_depth == 0) {
            /* 顶级逗号：切分元素边界 */
            if (cur == idx) {
                *out_len = (size_t)(q - elem_start);
                return elem_start;
            }
            cur++;
            elem_start = q + 1;   /* 下一个元素起点（跳过逗号） */
            /* 跳过逗号后的空格 */
            while (*elem_start == ' ') elem_start++;
        }
    }
    return NULL;
}

/* 从顶层 json 里找指定 key 的嵌套对象值（{"act":"hangup","arg":""}），
 * 返回对象起始指针 + 长度（含 {}）。简化版：只找第一个同名 key。 */
static const char *jobj_at(const char *json, const char *key, size_t *out_len)
{
    if (!json || !key || !out_len) return NULL;
    size_t klen = strlen(key);
    const char *p = json;
    while ((p = strstr(p, "\"")) != NULL) {
        if (strncmp(p + 1, key, klen) == 0 && p[klen + 1] == '\"') {
            const char *colon = strchr(p + klen + 2, ':');
            if (!colon) return NULL;
            const char *brace = strchr(colon, '{');
            if (!brace) return NULL;
            int depth = 0, in_str = 0;
            for (const char *q = brace; *q; ++q) {
                if (*q == '\\' && in_str) { ++q; continue; }
                if (*q == '"') { in_str = !in_str; continue; }
                if (in_str) continue;
                if (*q == '{') depth++;
                else if (*q == '}') {
                    depth--;
                    if (depth == 0) {
                        *out_len = (size_t)(q - brace + 1);
                        return brace;
                    }
                }
            }
            return NULL;
        }
        p++;
    }
    return NULL;
}

/* 纯 JSON → profile 解析（不碰全局表、不加锁），供锁外预解析后原子发布 */
static int ivr_parse_profile_into(const char *name, const char *tenant,
                                  const char *nodes_json, const char *entry_node,
                                  ivr_profile_t *dst)
{
    if (!name || !nodes_json || !dst) return NSBC_INVAL;
    memset(dst, 0, sizeof(*dst));
    snprintf(dst->name, sizeof(dst->name), "%s", name);
    snprintf(dst->entry, sizeof(dst->entry), "%s",
             (entry_node && entry_node[0]) ? entry_node : "main");
    if (tenant && tenant[0])
        snprintf(dst->tenant, sizeof(dst->tenant), "%s", tenant);

    /* 解析 nodes 数组 */
    int n = 0;
    for (int i = 0; i < IVR_NODE_MAX; ++i) {
        size_t elem_len = 0;
        const char *elem = jarray_at(nodes_json, i, &elem_len);
        if (!elem) break;
        char buf[8192];
        if (elem_len >= sizeof(buf)) elem_len = sizeof(buf) - 1;
        memcpy(buf, elem, elem_len); buf[elem_len] = '\0';

        ivr_node_t *nd = &dst->nodes[n];
        jstr(buf, "name", nd->name, sizeof(nd->name));
        jstr(buf, "prompt", nd->prompt, sizeof(nd->prompt));
        nd->initial_timeout_s    = jint(buf, "initial_timeout_s", 5);
        nd->interdigit_timeout_s = jint(buf, "interdigit_timeout_s", 3);
        nd->max_retries          = jint(buf, "max_retries", 3);

        /* 节点类型 + 收号参数（collect：如“请输入分机号，按 # 结束”）。
         * 旧数据没有 type 字段 → 默认 menu，行为完全不变。 */
        {
            char type[16] = "";
            char term[8]   = "";
            jstr(buf, "type", type, sizeof(type));
            nd->kind = (strcmp(type, "collect") == 0) ? IVR_KIND_COLLECT
                                                      : IVR_KIND_MENU;
            nd->collect_min_digits = jint(buf, "collect_min_digits", 1);
            nd->collect_max_digits = jint(buf, "collect_max_digits", 4);
            jstr(buf, "collect_terminator", term, sizeof(term));
            nd->collect_terminator = term[0];
            jstr(buf, "collect_prefix", nd->collect_prefix,
                 sizeof(nd->collect_prefix));

            /* 收号完成动作：transfer(缺省) / http_transfer / http_notify / http_menu */
            {
                char fin[16] = "";
                jstr(buf, "collect_finish", fin, sizeof(fin));
                if (strcmp(fin, "http") == 0 || strcmp(fin, "http_transfer") == 0)
                    nd->collect_finish = 1;
                else if (strcmp(fin, "http_notify") == 0)
                    nd->collect_finish = 2;
                else if (strcmp(fin, "http_menu") == 0)
                    nd->collect_finish = 3;
                else
                    nd->collect_finish = 0;
                jstr(buf, "collect_http_url", nd->collect_http_url,
                     sizeof(nd->collect_http_url));
                nd->collect_http_insecure = jint(buf, "collect_http_insecure", 0);
            }

            /* 收号结束提示音 / 转接失败处理 / HTTP 后进入的菜单节点 */
            jstr(buf, "collect_prompt", nd->collect_prompt,
                 sizeof(nd->collect_prompt));
            jstr(buf, "collect_http_prompt", nd->collect_http_prompt,
                 sizeof(nd->collect_http_prompt));
            jstr(buf, "collect_hangup_prompt", nd->collect_hangup_prompt,
                 sizeof(nd->collect_hangup_prompt));
            nd->collect_ringback = jint(buf, "collect_ringback", 1);
            jstr(buf, "collect_fail_prompt", nd->collect_fail_prompt,
                 sizeof(nd->collect_fail_prompt));
            jstr(buf, "collect_fail_goto", nd->collect_fail_goto,
                 sizeof(nd->collect_fail_goto));
            jstr(buf, "collect_next_node", nd->collect_next_node,
                 sizeof(nd->collect_next_node));
            /* finish=3 没配目标节点 → 降级为 HTTP 通知后挂断，避免挂住呼叫 */
            if (nd->collect_finish == 3 && !nd->collect_next_node[0]) {
                llog(LOG_WARN, "ivr",
                     "node '%s': collect_finish=http_menu 缺少 collect_next_node → 降级为 http_notify",
                     nd->name);
                nd->collect_finish = 2;
            }

            if (nd->collect_min_digits < 1)
                nd->collect_min_digits = 1;
            if (nd->collect_max_digits < nd->collect_min_digits)
                nd->collect_max_digits = nd->collect_min_digits;
            if (nd->collect_max_digits > IVR_DIGITS_MAX - 1)
                nd->collect_max_digits = IVR_DIGITS_MAX - 1;
        }

        /* timeout_action / invalid_action —— 用 jobj_at 提取嵌套对象后再调 jaction，
         * 避免直接从顶层 buf 瞎猜 act/arg 字段。action 是 ivr_action_t 结构体（不是 enum 指针）。 */
        {
            size_t ta_len = 0;
            const char *ta = jobj_at(buf, "timeout_action", &ta_len);
            if (ta && ta_len > 2) {
                char tobj[512];
                size_t tl = ta_len < sizeof(tobj) - 1 ? ta_len : sizeof(tobj) - 1;
                memcpy(tobj, ta, tl); tobj[tl] = '\0';
                jaction(tobj, &nd->timeout_action.act, nd->timeout_action.arg, sizeof(nd->timeout_action.arg));
            } else {
                nd->timeout_action.act = IVR_ACT_HANGUP; nd->timeout_action.arg[0] = '\0';
            }
        }
        {
            size_t ia_len = 0;
            const char *ia = jobj_at(buf, "invalid_action", &ia_len);
            if (ia && ia_len > 2) {
                char iobj[512];
                size_t il = ia_len < sizeof(iobj) - 1 ? ia_len : sizeof(iobj) - 1;
                memcpy(iobj, ia, il); iobj[il] = '\0';
                jaction(iobj, &nd->invalid_action.act, nd->invalid_action.arg, sizeof(nd->invalid_action.arg));
            } else {
                nd->invalid_action.act = IVR_ACT_HANGUP; nd->invalid_action.arg[0] = '\0';
            }
        }

        /* choices 数组 */
        int ci = 0;
        for (int j = 0; j < 16 && ci < 16; ++j) {
            size_t choice_len = 0;
            const char *choice = jarray_at(buf, j, &choice_len);
            if (!choice) break;
            char cbuf[512];
            if (choice_len >= sizeof(cbuf)) choice_len = sizeof(cbuf) - 1;
            memcpy(cbuf, choice, choice_len); cbuf[choice_len] = '\0';
            /* 跳过非 choice 对象（timeout_action/invalid_action 是嵌套对象，
             * 没有 key 字段；choices 数组元素必须有 key） */
            char test[8];
            if (jstr(cbuf, "key", test, sizeof(test)) != 0) continue;

            ivr_choice_t *ch = &nd->choices[ci];
            jstr(cbuf, "key", ch->key, sizeof(ch->key));
            jaction(cbuf, &ch->action.act, ch->action.arg, sizeof(ch->action.arg));
            ci++;
        }
        nd->nchoices = ci;

        n++;
    }
    dst->n_nodes = n;
    if (n >= IVR_NODE_MAX) {
        size_t extra = 0;
        if (jarray_at(nodes_json, IVR_NODE_MAX, &extra) != NULL)
            llog(LOG_WARN, "ivr",
                 "profile '%s' nodes exceed IVR_NODE_MAX=%d, extra nodes ignored",
                 name, IVR_NODE_MAX);
    }
    return NSBC_OK;
}

/* 单条 upsert：锁外解析到临时缓冲，wrlock 内只做定长 memcpy 换槽，
 * 避免写锁内逐节点解析长时间阻塞读侧，且读侧永远看到完整 profile。 */
int ivr_reload_json(const char *name, const char *tenant,
                    const char *nodes_json, const char *entry_node)
{
    if (!name || !nodes_json) return NSBC_INVAL;
    ivr_profile_t *tmp = (ivr_profile_t *)calloc(1, sizeof(*tmp));
    if (!tmp) return NSBC_NOMEM;
    int rc = ivr_parse_profile_into(name, tenant, nodes_json, entry_node, tmp);
    if (rc != NSBC_OK) { free(tmp); return rc; }

    pthread_rwlock_wrlock(&g_ivr_lock);
    int slot = -1;
    for (int i = 0; i < g_ivr_nprofiles; ++i) {
        if (strcmp(g_ivr_profiles[i].name, name) == 0 &&
            (!tenant || !tenant[0] || !g_ivr_profiles[i].tenant[0] ||
             strcmp(g_ivr_profiles[i].tenant, tenant) == 0)) {
            slot = i; break;
        }
    }
    if (slot < 0) {
        if (g_ivr_nprofiles >= IVR_MAX_PROFILES) {
            pthread_rwlock_unlock(&g_ivr_lock);
            free(tmp);
            return NSBC_NOMEM;
        }
        slot = g_ivr_nprofiles++;
    }
    memcpy(&g_ivr_profiles[slot], tmp, sizeof(*tmp));
    int n = tmp->n_nodes;
    pthread_rwlock_unlock(&g_ivr_lock);
    free(tmp);
    llog(LOG_INFO, "ivr", "reload profile name=%s tenant=%s nodes=%d",
         name, tenant ? tenant : "-", n);
    return NSBC_OK;
}

/* ------- session 状态机 ------- */

struct ivr_sess {
    const ivr_profile_t *p;
    void               *call_key;
    ivr_ops_t           ops;
    const ivr_node_t   *cur;
    const ivr_node_t   *entry;         /* 入口节点（延迟启动时 begin 用） */
    char                buf[IVR_DIGITS_MAX];
    int                 blen;
    int                 retries;
    int                 finished;
    uint64_t            deadline_ms;   /* 收号超时；0=尚未开始计时（等放音结束） */
    int                 phase;         /* 0=首位等待, 1=位间等待 */
    int                 begun;         /* 1=已进入入口节点（延迟启动已完成） */
    int                 await_prompt_end; /* 1=正在放提示音，放完才 arm 首位超时 */
    int                 after_play_hangup;/* 1=本次放音结束后挂机（PLAY 终态动作） */
    /* 放音结束后要做什么（收号完成提示音 / 转接失败提示音播完再继续）：
     *   0 = 无（常规节点提示音，播完开始收号计时）
     *   1 = 输出 pend_act 终态动作
     *   2 = 进入 pend_act.arg 指定的菜单节点 */
    int                 pend;
    ivr_action_t        pend_act;
    int                 refs;          /* 引用计数：glue 执行动作期间防并发回收 */
};

static const ivr_node_t *node_find(const ivr_profile_t *p, const char *name)
{
    if (!p) return NULL;
    for (int i = 0; i < p->n_nodes; ++i) {
        if (strcmp(p->nodes[i].name, name) == 0)
            return &p->nodes[i];
    }
    return NULL;
}

static void enter_node(ivr_sess_t *s, const ivr_node_t *n)
{
    s->cur = n;
    s->buf[0] = '\0';
    s->blen = 0;
    s->phase = 0;             /* 首位等待 */
    s->deadline_ms = 0;
    s->await_prompt_end = 0;
    s->after_play_hangup = 0;
    s->pend = 0;
    if (s->ops.play != NULL && n->prompt[0] != '\0') {
        int rc = s->ops.play(s->ops.ud, s->call_key, n->prompt, 0);
        if (rc == NSBC_OK) {
            /* 放音异步：等 ivr_on_prompt_end 再 arm 首位超时 */
            s->await_prompt_end = 1;
            return;
        }
        /* 放音失败（文件缺失/媒体未就绪）不能卡死呼叫——直接进入收号计时 */
        llog(LOG_WARN, "ivr", "play '%s' rc=%d → 跳过提示音直接收号",
             n->prompt, rc);
    }
    /* 无 prompt / 放音失败 — 直接 arm 收号超时（首位阶段） */
    s->deadline_ms = nsbc_now_ms() + (uint64_t)n->initial_timeout_s * 1000u;
}

/* 建会话 + 私有 profile 快照（不进入节点；begin/start 再放音） */
static ivr_sess_t *session_create(const ivr_profile_t *p, const char *entry,
                                  void *call_key, const ivr_ops_t *ops,
                                  int *rc_out)
{
    *rc_out = NSBC_OK;
    /* 会话持有 profile 的私有快照：reload 会 memset 表内 profile，
     * 直接挂裸指针会让进行中的 IVR 读到清零结构。持读锁拷贝，避免撕裂。 */
    ivr_profile_t *snap = (ivr_profile_t *)malloc(sizeof(*snap));
    if (!snap) { *rc_out = NSBC_NOMEM; return NULL; }
    pthread_rwlock_rdlock(&g_ivr_lock);
    *snap = *p;
    pthread_rwlock_unlock(&g_ivr_lock);

    const ivr_node_t *n = node_find(snap, entry);
    if (!n) {
        llog(LOG_WARN, "ivr", "entry node '%s' not found in profile '%s'",
             entry, snap->name);
        free(snap);
        *rc_out = NSBC_NOENT;
        return NULL;
    }
    ivr_sess_t *s = (ivr_sess_t *)calloc(1, sizeof(*s));
    if (!s) {
        free(snap);
        *rc_out = NSBC_NOMEM;
        return NULL;
    }
    s->p = snap;
    s->call_key = call_key;
    s->ops = *ops;
    s->entry = n;
    s->refs = 1;
    return s;
}

int ivr_session_start(const ivr_profile_t *p, const char *entry,
                      void *call_key, const ivr_ops_t *ops,
                      ivr_sess_t **out)
{
    if (!p || !entry || !call_key || !ops || !out)
        return NSBC_INVAL;
    int rc = NSBC_OK;
    ivr_sess_t *s = session_create(p, entry, call_key, ops, &rc);
    if (!s) return rc;
    s->begun = 1;
    enter_node(s, s->entry);
    *out = s;
    return NSBC_OK;
}

/* 延迟启动：媒体 relay 尚未建立时（dialplan app_chain 同步阶段）先建会话，
 * 由调用方在 relay 就绪后调 ivr_session_begin 播放入口提示音。 */
int ivr_session_start_pending(const ivr_profile_t *p, const char *entry,
                              void *call_key, const ivr_ops_t *ops,
                              ivr_sess_t **out)
{
    if (!p || !entry || !call_key || !ops || !out)
        return NSBC_INVAL;
    int rc = NSBC_OK;
    ivr_sess_t *s = session_create(p, entry, call_key, ops, &rc);
    if (!s) return rc;
    *out = s;
    return NSBC_OK;
}

int ivr_session_begin(ivr_sess_t *s)
{
    if (!s || !s->entry) return NSBC_INVAL;
    if (s->begun) return NSBC_OK;
    s->begun = 1;
    s->retries = 0;
    enter_node(s, s->entry);
    return NSBC_OK;
}

/* 会话引用计数：glue 执行终态动作（转接可能同步销毁呼叫并触发 cleanup）
 * 期间必须保证会话不被并发回收，否则动作返回后 free 的是已释放内存。 */
void ivr_session_ref(ivr_sess_t *s)
{
    if (!s) return;
    __atomic_add_fetch(&s->refs, 1, __ATOMIC_RELAXED);
}

void ivr_session_end(ivr_sess_t *s)
{
    if (!s) return;
    if (__atomic_sub_fetch(&s->refs, 1, __ATOMIC_ACQ_REL) != 0) return;
    free((void *)s->p);   /* ivr_session_start 的私有快照 */
    s->p = NULL;
    free(s);
}

/* 前缀匹配：choice.key == buf（精确）或 choice.key 以 buf 开头（前缀）
 * 精确命中返回 EXACT(1)，前缀命中返回 PREFIX(0)，无匹配返回 -1 */
static int match_choice(const ivr_node_t *n, const char *buf, const ivr_choice_t **out_exact, const ivr_choice_t **out_prefix)
{
    *out_exact = NULL;
    *out_prefix = NULL;
    for (int i = 0; i < n->nchoices; ++i) {
        const char *key = n->choices[i].key;
        if (!key || strcmp(key, "t") == 0) continue;
        if (strcmp(key, buf) == 0) {
            *out_exact = &n->choices[i];
            return 1;
        }
        size_t bl = strlen(buf);
        if (strncmp(key, buf, bl) == 0 && strlen(key) > bl)
            *out_prefix = &n->choices[i];
    }
    return (*out_exact || *out_prefix) ? 0 : -1;
}

/* ---- 收号节点（collect）：把已收号码转成转接动作 ----
 * 目标 = collect_prefix + 已收号码（前缀用于加拨出局字冠/业务号段）。 */

/* 收号结束提示音：先放 clip，播完由 ivr_on_prompt_end 输出 act（pend=1）
 * 或进入 node（pend=2）。clip 为空/放音失败 → 立即执行，不卡呼叫。 */
static int collect_play_then(ivr_sess_t *s, const char *clip,
                             const ivr_action_t *act, const char *node,
                             ivr_action_t *out_act)
{
    if (clip && clip[0] && s->ops.play) {
        int rc = s->ops.play(s->ops.ud, s->call_key, clip, 0);
        if (rc == NSBC_OK) {
            memset(&s->pend_act, 0, sizeof(s->pend_act));
            if (node && node[0]) {
                s->pend = 2;
                snprintf(s->pend_act.arg, sizeof(s->pend_act.arg), "%s", node);
            } else {
                s->pend = 1;
                s->pend_act = *act;
            }
            s->await_prompt_end = 1;
            s->finished = 1;
            llog(LOG_INFO, "ivr", "collect prompt '%s' call=%p → pend=%d arg=%s",
                 clip, s->call_key, s->pend, s->pend_act.arg);
            return 0;
        }
        llog(LOG_WARN, "ivr", "collect prompt '%s' rc=%d → 跳过提示音",
             clip, rc);
    }
    if (node && node[0]) {
        const ivr_node_t *nx = node_find(s->p, node);
        if (nx) {
            s->retries = 0;
            s->finished = 0;
            enter_node(s, nx);
            return 0;
        }
        llog(LOG_WARN, "ivr", "collect next node '%s' not found → 挂机", node);
        memset(out_act, 0, sizeof(*out_act));
        out_act->act = IVR_ACT_HANGUP;
        s->finished = 1;
        return 1;
    }
    if (!act) {
        memset(out_act, 0, sizeof(*out_act));
        out_act->act = IVR_ACT_HANGUP;
        s->finished = 1;
        return 1;
    }
    *out_act = *act;
    s->finished = 1;
    return 1;
}

static int collect_emit_transfer(ivr_sess_t *s, ivr_action_t *out_act)
{
    const ivr_node_t *n = s->cur;
    ivr_action_t act;
    memset(&act, 0, sizeof(act));
    act.no_ringback = n->collect_ringback ? 0 : 1;
    /* 放音选择：三种完成方式各自独立配提示音，缺省回落到 collect_prompt */
    const char *clip = n->collect_prompt;
    if (n->collect_finish == 1 || n->collect_finish == 3) {
        if (n->collect_http_prompt[0]) clip = n->collect_http_prompt;
    } else if (n->collect_finish == 2) {
        if (n->collect_hangup_prompt[0]) clip = n->collect_hangup_prompt;
    }

    /* 收号完成 = HTTP（查询后转接 / 通知后挂断 / 查询后进菜单）：
     * 交给 glue 的异步 worker（{digits} 由 glue 替换），不在这里同步请求，
     * 避免阻塞 RTP/信令线程。 */
    if (n->collect_finish != 0 && n->collect_http_url[0]) {
        act.act = IVR_ACT_HTTP_QUERY;
        snprintf(act.url, sizeof(act.url), "%s", n->collect_http_url);
        act.insecure = n->collect_http_insecure ? 1 : 0;
        if (n->collect_finish == 2) {
            /* 纯通知：查询后挂断，不保留兜底号码 */
            act.arg[0] = '\0';
        } else if (n->collect_finish != 3) {
            /* 查询后转接：响应不可用时转 prefix+号码 */
            snprintf(act.arg, sizeof(act.arg), "%s%s",
                     n->collect_prefix, s->buf);
        }
        llog(LOG_INFO, "ivr",
             "collect node=%s digits='%s' → http(%d) %s (fallback='%s' next='%s')",
             n->name, s->buf, n->collect_finish, act.url, act.arg,
             n->collect_next_node);
        return collect_play_then(s, clip, &act, NULL, out_act);
    }

    /* finish=3 但没配 URL：直接进入目标菜单节点（放音并继续收键） */
    if (n->collect_finish == 3) {
        llog(LOG_INFO, "ivr",
             "collect node=%s digits='%s' → jump node '%s' (no URL)",
             n->name, s->buf, n->collect_next_node);
        return collect_play_then(s, clip, NULL,
                                 n->collect_next_node, out_act);
    }

    act.act = IVR_ACT_TRANSFER;
    snprintf(act.arg, sizeof(act.arg), "%s%s", n->collect_prefix, s->buf);
    llog(LOG_INFO, "ivr", "collect node=%s digits='%s' → transfer '%s'",
         n->name, s->buf, act.arg);
    return collect_play_then(s, clip, &act, NULL, out_act);
}

/* 收号位数不足/异常：按无效输入处理（重播提示音重试，用完走 invalid_action） */
static int collect_invalid(ivr_sess_t *s, ivr_action_t *out_act)
{
    const ivr_node_t *n = s->cur;
    if (s->retries < n->max_retries) {
        ++s->retries;
        s->buf[0] = '\0';
        s->blen = 0;
        enter_node(s, n);          /* 重播提示音 + 重新 arm 首位超时 */
        return 0;
    }
    memset(out_act, 0, sizeof(*out_act));
    *out_act = n->invalid_action;
    s->finished = 1;
    return 1;
}

int ivr_on_dtmf(ivr_sess_t *s, char digit, ivr_action_t *out_act)
{
    if (!s || !out_act || !s->cur) return NSBC_INVAL;
    if (s->finished) return NSBC_INVAL;

    /* ---- 收号节点：任意数字都计入号码，不做按键匹配 ----
     * 结束键 → 位数够就转接，不够按无效输入；
     * 满位（collect_max_digits）→ 立即转接；否则等位间超时/后续按键。 */
    if (s->cur->kind == IVR_KIND_COLLECT) {
        if (s->blen >= IVR_DIGITS_MAX - 1)
            return collect_invalid(s, out_act);
        if (s->cur->collect_terminator && digit == s->cur->collect_terminator) {
            if (s->blen >= s->cur->collect_min_digits)
                return collect_emit_transfer(s, out_act);
            return collect_invalid(s, out_act);
        }
        s->buf[s->blen++] = digit;
        s->buf[s->blen] = '\0';
        s->phase = 1;                       /* 位间等待 */
        if (s->blen >= s->cur->collect_max_digits)
            return collect_emit_transfer(s, out_act);
        s->deadline_ms = nsbc_now_ms() +
                         (uint64_t)s->cur->interdigit_timeout_s * 1000u;
        return 0;
    }

    /* 累积 digits */
    if (s->blen >= IVR_DIGITS_MAX - 1) {
        /* buffer 满 — invalid */
        *out_act = s->cur->invalid_action;
        s->finished = 1;
        return 1;
    }
    s->buf[s->blen++] = digit;
    s->buf[s->blen] = '\0';
    s->phase = 1; /* 位间 */

    const ivr_choice_t *exact = NULL;
    const ivr_choice_t *prefix = NULL;
    int rc = match_choice(s->cur, s->buf, &exact, &prefix);

    if (rc == 1 && exact) {
        /* 精确命中 — 执行动作 */
        if (exact->action.act == IVR_ACT_SUBMENU) {
            /* 跳节点 — 不终态，继续收号（新节点自己 enter → play prompt → arm 超时） */
            const ivr_node_t *next = node_find(s->p, exact->action.arg);
            if (next) {
                s->retries = 0;   /* 子菜单各节点独立重试预算 */
                enter_node(s, next);
                return 0;
            } else {
                llog(LOG_WARN, "ivr", "submenu target '%s' not found in '%s'",
                     exact->action.arg, s->p->name);
                /* 降级：invalid */
                if (s->retries < s->cur->max_retries) {
                    ++s->retries;
                    enter_node(s, s->cur);
                    return 0;
                }
                *out_act = s->cur->invalid_action;
                s->finished = 1;
                return 1;
            }
        }
        *out_act = exact->action;
        s->finished = 1;
        return 1;
    }
    if (rc == 0 && prefix) {
        /* 仅前缀命中 — 继续收号，arm 位间超时 */
        s->deadline_ms = nsbc_now_ms() + (uint64_t)s->cur->interdigit_timeout_s * 1000u;
        return 0;
    }

    /* 无任何匹配 */
    if (s->retries < s->cur->max_retries) {
        ++s->retries;
        s->buf[0] = '\0'; s->blen = 0;
        enter_node(s, s->cur);
        return 0;
    }
    *out_act = s->cur->invalid_action;
    s->finished = 1;
    return 1;
}

int ivr_on_timeout(ivr_sess_t *s, ivr_action_t *out_act)
{
    if (!s || !out_act || !s->cur) return NSBC_INVAL;
    if (s->finished) return NSBC_INVAL;

    /* 收号节点：停顿即视为输入结束（位数达最小值 → 转接，不足 → 无效重试）；
     * 一个字都没收（blen=0）时继续走下面通用的重试/兜底路径。 */
    if (s->cur->kind == IVR_KIND_COLLECT && s->blen > 0) {
        if (s->blen >= s->cur->collect_min_digits)
            return collect_emit_transfer(s, out_act);
        return collect_invalid(s, out_act);
    }

    /* 显式超时键 t 优先 */
    for (int i = 0; i < s->cur->nchoices; ++i) {
        if (strcmp(s->cur->choices[i].key, "t") == 0) {
            *out_act = s->cur->choices[i].action;
            s->finished = 1;
            return 1;
        }
    }
    if (s->retries < s->cur->max_retries) {
        ++s->retries;
        enter_node(s, s->cur);
        return 0;
    }
    *out_act = s->cur->timeout_action;
    s->finished = 1;
    return 1;
}

/* 放音结束回调：node 提示音播完 → 开始首位超时；
 * PLAY 终态动作播完 → 输出 HANGUP（返回 1）。
 * 已在放音期间按键（barge-in，blen>0）时不重置超时，保留位间计时。 */
int ivr_on_prompt_end(ivr_sess_t *s, ivr_action_t *out_act)
{
    if (!s || !s->cur) return 0;
    s->await_prompt_end = 0;
    if (s->after_play_hangup) {
        s->after_play_hangup = 0;
        s->finished = 1;
        if (out_act) {
            memset(out_act, 0, sizeof(*out_act));
            out_act->act = IVR_ACT_HANGUP;
        }
        return 1;
    }
    /* 收号结束提示音 / 转接失败提示音播完 → 执行准备好的动作或进入节点 */
    if (s->pend == 1) {
        s->pend = 0;
        if (out_act) {
            *out_act = s->pend_act;
            llog(LOG_INFO, "ivr", "prompt end → act=%d arg=%s call=%p",
                 (int)out_act->act, out_act->arg, s->call_key);
            return 1;
        }
        return 0;
    }
    if (s->pend == 2) {
        const ivr_node_t *nx = node_find(s->p, s->pend_act.arg);
        s->pend = 0;
        if (nx) {
            s->retries = 0;
            s->finished = 0;
            enter_node(s, nx);
            llog(LOG_INFO, "ivr", "prompt end → enter node '%s' call=%p",
                 nx->name, s->call_key);
            return 0;
        }
        llog(LOG_WARN, "ivr", "prompt end: node '%s' not found → 挂机",
             s->pend_act.arg);
        s->finished = 1;
        if (out_act) {
            memset(out_act, 0, sizeof(*out_act));
            out_act->act = IVR_ACT_HANGUP;
            return 1;
        }
        return 0;
    }
    if (s->blen == 0) {
        s->phase = 0;
        s->deadline_ms = nsbc_now_ms() + (uint64_t)s->cur->initial_timeout_s * 1000u;
    } else {
        /* 放音期间已按键（barge-in）：提示音播完后重新开始位间计时，
         * 避免长提示音把位间超时"耗尽"导致误判超时。 */
        s->deadline_ms = nsbc_now_ms() + (uint64_t)s->cur->interdigit_timeout_s * 1000u;
    }
    return 0;
}

/* 执行终态动作（转接/挂机/放音后挂机/留言降级/HTTP 查询降级）。
 * 返回 NSBC_OK 表示动作已下达，调用方应回收会话。 */
int ivr_exec_action(ivr_sess_t *s, const ivr_action_t *act)
{
    if (!s || !act) return NSBC_INVAL;
    switch (act->act) {
    case IVR_ACT_TRANSFER:
        if (!s->ops.transfer) return NSBC_NOTSUP;
        return s->ops.transfer(s->ops.ud, s->call_key, act->arg,
                               act->no_ringback ? 0 : 1);

    case IVR_ACT_HANGUP:
        if (!s->ops.hangup) return NSBC_NOTSUP;
        return s->ops.hangup(s->ops.ud, s->call_key);

    case IVR_ACT_PLAY:
        if (!s->ops.play || act->arg[0] == '\0') return NSBC_INVAL;
        if (s->ops.play(s->ops.ud, s->call_key, act->arg, 0) != NSBC_OK)
            return s->ops.hangup ? s->ops.hangup(s->ops.ud, s->call_key)
                                 : NSBC_NOTSUP;
        /* 播完再挂机：放音结束由 glue 的 pb_status 轮询触发 ivr_on_prompt_end */
        s->await_prompt_end = 1;
        s->after_play_hangup = 1;
        return NSBC_OK;

    case IVR_ACT_VOICEMAIL:
        /* 无语音信箱模块：有目标号时降级为转接，否则挂机 */
        if (act->arg[0] && s->ops.transfer)
            return s->ops.transfer(s->ops.ud, s->call_key, act->arg,
                                   act->no_ringback ? 0 : 1);
        return s->ops.hangup ? s->ops.hangup(s->ops.ud, s->call_key)
                             : NSBC_NOTSUP;

    case IVR_ACT_HTTP_QUERY: {
        char target[IVR_TARGET_MAX] = "";
        int rb = act->no_ringback ? 0 : 1;
        if (s->ops.http_get && s->ops.transfer) {
            int rc = s->ops.http_get(s->ops.ud,
                                     act->url[0] ? act->url : act->arg,
                                     ivr_digits(s), target, sizeof(target));
            if (rc == NSBC_OK && target[0])
                return s->ops.transfer(s->ops.ud, s->call_key, target, rb);
        }
        /* 收号 HTTP 的兜底：url 非空且 arg 有值 → 响应不可用时转已收号码 */
        if (act->url[0] && act->arg[0] && s->ops.transfer)
            return s->ops.transfer(s->ops.ud, s->call_key, act->arg, rb);
        return s->ops.hangup ? s->ops.hangup(s->ops.ud, s->call_key)
                             : NSBC_NOTSUP;
    }

    case IVR_ACT_MENU:
    default:
        return NSBC_OK;
    }
}

const char *ivr_digits(const ivr_sess_t *s)
{
    return s ? s->buf : NULL;
}

/* HTTP 查询结果回填：glue 的异步 worker 完成请求后在 sweep 里调用。
 *   finish=3（http_menu）：忽略响应体，进入 collect_next_node 放音并继续收键
 *   finish=1（http_transfer）：响应体非空 → 转响应体；否则转 prefix+号码
 *   finish=2（http_notify）：响应体不用，直接挂机 */
int ivr_on_http_result(ivr_sess_t *s, const char *resp, ivr_action_t *out_act)
{
    if (!s || !out_act) return NSBC_INVAL;
    memset(out_act, 0, sizeof(*out_act));
    const ivr_node_t *n = s->cur;

    if (n && n->collect_finish == 3) {
        const ivr_node_t *nx = node_find(s->p, n->collect_next_node);
        if (nx) {
            s->retries = 0;
            s->pend = 0;
            s->finished = 0;
            enter_node(s, nx);
            llog(LOG_INFO, "ivr", "http result → enter node '%s' call=%p",
                 nx->name, s->call_key);
            return 0;
        }
        llog(LOG_WARN, "ivr", "http result: next node '%s' not found → 挂机",
             n->collect_next_node);
        out_act->act = IVR_ACT_HANGUP;
        s->finished = 1;
        return 1;
    }

    /* finish=2（http_notify）：只做通知，响应体一律不用，查询结束即挂机 */
    if (n && n->collect_finish == 2) {
        out_act->act = IVR_ACT_HANGUP;
        s->finished = 1;
        llog(LOG_INFO, "ivr", "http notify done → hangup call=%p", s->call_key);
        return 1;
    }

    const char *target = (resp && resp[0]) ? resp : NULL;
    char fallback[IVR_TARGET_MAX] = "";
    if (!target && n && n->collect_finish == 1) {
        snprintf(fallback, sizeof(fallback), "%s%s",
                 n->collect_prefix, s->buf);
        if (fallback[0]) target = fallback;
    }
    if (target) {
        out_act->act = IVR_ACT_TRANSFER;
        out_act->no_ringback = (n && n->collect_ringback) ? 0 : 1;
        snprintf(out_act->arg, sizeof(out_act->arg), "%s", target);
        llog(LOG_INFO, "ivr", "http result → transfer '%s' call=%p",
             out_act->arg, s->call_key);
    } else {
        out_act->act = IVR_ACT_HANGUP;
        llog(LOG_INFO, "ivr", "http result empty → hangup call=%p", s->call_key);
    }
    s->finished = 1;
    return 1;
}

/* 转接失败（同步可感知的失败）：按节点配置放失败提示音后挂机，或跳回指定菜单 */
int ivr_on_transfer_fail(ivr_sess_t *s, ivr_action_t *out_act)
{
    if (!s || !out_act) return NSBC_INVAL;
    memset(out_act, 0, sizeof(*out_act));
    const ivr_node_t *n = s->cur;
    const char *clip  = (n && n->kind == IVR_KIND_COLLECT) ? n->collect_fail_prompt : "";
    const char *go    = (n && n->kind == IVR_KIND_COLLECT) ? n->collect_fail_goto : "";

    /* 失败后回到菜单继续（放失败提示音 → 跳转；或直接跳转） */
    if (go[0]) {
        if (!node_find(s->p, go)) {
            llog(LOG_WARN, "ivr", "transfer fail goto '%s' not found → 挂机", go);
        } else {
            return collect_play_then(s, clip, NULL, go, out_act);
        }
    }
    /* 只放失败提示音，播完挂机 */
    {
        ivr_action_t hang;
        memset(&hang, 0, sizeof(hang));
        hang.act = IVR_ACT_HANGUP;
        if (clip[0] && s->ops.play && s->ops.play(s->ops.ud, s->call_key, clip, 0) == NSBC_OK) {
            memset(&s->pend_act, 0, sizeof(s->pend_act));
            s->pend = 1;
            s->pend_act = hang;
            s->await_prompt_end = 1;
            s->finished = 1;
            llog(LOG_INFO, "ivr", "transfer fail prompt '%s' → 播完挂机 call=%p",
                 clip, s->call_key);
            return 0;
        }
    }
    out_act->act = IVR_ACT_HANGUP;
    s->finished = 1;
    return 1;
}

/* ------- 时间轮 hook：检查是否到收号 deadline -------
 * ivr_compute_timeout：只计算动作，不执行（glue 在锁外执行，避免与 reactor 死锁）
 * 返回 1=终态动作已写入 out_act，0=继续等待/重试中，<0=状态异常。 */
int ivr_compute_timeout(ivr_sess_t *s, uint64_t now_ms, ivr_action_t *out_act)
{
    if (!s || !s->cur) return 0;
    if (s->finished) return 0;
    if (s->await_prompt_end || s->deadline_ms == 0) return 0;
    if (now_ms < s->deadline_ms) return 0;
    if (!out_act) return NSBC_INVAL;
    memset(out_act, 0, sizeof(*out_act));
    return ivr_on_timeout(s, out_act);
}

/* 旧接口：计算 + 立即执行（保持兼容，glue 不用） */
int ivr_check_timeout(ivr_sess_t *s, uint64_t now_ms)
{
    ivr_action_t act;
    int rc = ivr_compute_timeout(s, now_ms, &act);
    if (rc != 1) return rc < 0 ? -1 : 0;
    return ivr_exec_action(s, &act) == NSBC_OK ? 1 : -1;
}

/* ------- Web sync 推送入口：完整 IVR 菜单数组 -------
 *
 * 输入：[{"id":1,"name":"main_menu","tenant_id":1,"entry_node":"main",
 *         "nodes_json":[{"name":"main","prompt":"welcome.wav",...}],...}]
 * 遍历每条行 JSON，调 ivr_reload_json 解析 → 填 g_ivr_profiles 全局表。
 * 纯 C 解析（同 jstr/jint/jarray_at），不引 cJSON。
 */
int ivr_menus_reload_json(const char *json, char *err, size_t errsz)
{
    if (!json) return NSBC_INVAL;
    if (err && errsz) err[0] = '\0';

    /* P1：reload 全量替换 — 先在锁外解析到暂存数组，最后单次 wrlock 原子换表。
     * 消除旧实现"先清表解锁、再逐条填充"导致的全空/半表空窗期。 */
    ivr_profile_t *staged = (ivr_profile_t *)calloc(IVR_MAX_PROFILES, sizeof(*staged));
    if (!staged) {
        if (err && errsz) snprintf(err, errsz, "nomem");
        return NSBC_NOMEM;
    }
    int n_ok = 0, n_fail = 0, n_staged = 0;
    for (int i = 0; ; ++i) {
        size_t len = 0;
        const char *elem = jarray_at(json, i, &len);
        if (!elem || len == 0) break;   /* 防御：空数组或越界都终止 */
        /* 多级菜单的 nodes_json 轻松超过旧 16KB 栈缓冲（5 级树 + 每节点
         * 多条按键），旧实现会静默截断 → 丢节点/断链。按实际长度堆分配。 */
        if (len > IVR_RELOAD_ELEM_MAX) {
            llog(LOG_WARN, "ivr",
                 "reload_json elem[%d] too large (%lu > %d), skipped",
                 i, (unsigned long)len, IVR_RELOAD_ELEM_MAX);
            n_fail++;
            continue;
        }
        char *buf   = (char *)malloc(len + 1);
        char *nodes = (char *)malloc(len + 1);   /* 反转义后 ≤ 原始长度 */
        if (!buf || !nodes) {
            free(buf); free(nodes);
            n_fail++;
            break;
        }
        memcpy(buf, elem, len); buf[len] = '\0';
        nodes[0] = '\0';

        char name[IVR_NAME_MAX] = {0};
        char tenant[32] = {0};
        char entry[IVR_NAME_MAX] = "main";

        jstr(buf, "name", name, sizeof(name));
        jstr(buf, "entry_node", entry, sizeof(entry));
        /* tenant_id 转字符串 */
        int tid = jint(buf, "tenant_id", 1);
        snprintf(tenant, sizeof(tenant), "%d", tid);

        /* nodes_json 字段 —— 它本身是个 JSON 字符串。
         * jstr 内置转义引号还原（\" → "），正好直接用。 */
        if (jstr(buf, "nodes_json", nodes, len + 1) != 0) {
            /* 兼容：旧前端可能发 options_json */
            jstr(buf, "options_json", nodes, len + 1);
        }

        if (!name[0] || !nodes[0]) {
            /* 诊断：打印原始 JSON 和解析结果，帮前端对齐字段 */
            llog(LOG_WARN, "ivr",
                 "reload_json elem[%d] SKIP: name='%s' nodes=%s "
                 "raw=%.300s",
                 i, name, nodes[0] ? "(present)" : "(empty)", buf);
            free(buf); free(nodes);
            n_fail++;
            continue;
        }
        int slot = -1;
        for (int j = 0; j < n_staged; ++j) {
            if (strcmp(staged[j].name, name) == 0 &&
                (!tenant[0] || !staged[j].tenant[0] ||
                 strcmp(staged[j].tenant, tenant) == 0)) {
                slot = j; break;
            }
        }
        int is_new = (slot < 0);
        if (is_new) {
            if (n_staged >= IVR_MAX_PROFILES) {
                free(buf); free(nodes);
                llog(LOG_WARN, "ivr",
                     "reload_json profile table full (%d), skip '%s'",
                     IVR_MAX_PROFILES, name);
                n_fail++;
                continue;
            }
            slot = n_staged;
        }
        int rc = ivr_parse_profile_into(name, tenant, nodes, entry, &staged[slot]);
        free(buf); free(nodes);
        if (rc == NSBC_OK) {
            if (is_new) n_staged++;
            n_ok++;
        } else {
            llog(LOG_WARN, "ivr",
                 "reload_json elem[%d] ivr_parse rc=%d name='%s'",
                 i, rc, name);
            n_fail++;
        }
    }
    /* 单次 wrlock 整表原子替换（staged 为 calloc 零尾表，多余旧槽一并清零） */
    pthread_rwlock_wrlock(&g_ivr_lock);
    memcpy(g_ivr_profiles, staged, sizeof(g_ivr_profiles));
    g_ivr_nprofiles = n_staged;
    pthread_rwlock_unlock(&g_ivr_lock);
    free(staged);
    llog(LOG_INFO, "ivr", "reload_json: ok=%d fail=%d", n_ok, n_fail);
    if (err && errsz) snprintf(err, errsz, "ok=%d fail=%d", n_ok, n_fail);
    return n_fail > 0 ? NSBC_ERR : NSBC_OK;
}
