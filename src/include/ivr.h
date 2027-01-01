#ifndef NSBC_IVR_H
#define NSBC_IVR_H

/* IVR 自动语音应答（REQ-PBX-IVR-001~006）
 *
 * P0（规格口径）：放音/收号/菜单跳转/转接/超时重试。
 * P1：留言（挂 voicemail）、HTTP 查询（后台接口动态路由）。
 *
 * 执行模型：每呼叫一个 ivr_sess（菜单状态机），媒体动作（放音）
 * 经组合根回调到 media/play，按键经 dtmf 事件喂入；DigitMap 风格的
 * 首位/位间超时与重试次数由本状态机持有，时间轮在 core 装配。
 */
#include "nsbc_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define IVR_NAME_MAX     32
#define IVR_DIGITS_MAX   32
#define IVR_PROMPT_MAX   128
#define IVR_TARGET_MAX   64
#define IVR_HTTP_URL_MAX 192
#define IVR_NODE_MAX     128
#define IVR_MAX_RETRY    5

typedef enum {
    IVR_ACT_MENU = 0,      /* 留本层继续收号 */
    IVR_ACT_SUBMENU,       /* 跳节点 */
    IVR_ACT_TRANSFER,      /* 转分机/中继/振铃组 */
    IVR_ACT_PLAY,          /* 仅放音后返回/挂机 */
    IVR_ACT_VOICEMAIL,     /* 转语音信箱（P1） */
    IVR_ACT_HTTP_QUERY,    /* HTTP 查询决定目标（P1） */
    IVR_ACT_HANGUP
} ivr_act_t;

typedef struct {
    ivr_act_t act;
    char      arg[IVR_TARGET_MAX];    /* 节点名/目标号/放音文件名 */
    char      url[IVR_HTTP_URL_MAX];  /* HTTP_QUERY 用 */
    int       insecure;               /* HTTPS 跳过证书校验（自签证书场景） */
    int       no_ringback;            /* TRANSFER：1=不放内置回铃音（缺省 0=放） */
} ivr_action_t;

typedef struct {
    char        key[8];               /* 单键/多键前缀（t 超时键） */
    ivr_action_t action;
} ivr_choice_t;

/* 节点类型：menu=按键菜单（缺省）；collect=收号转接（“请输入分机号”） */
#define IVR_KIND_MENU     0
#define IVR_KIND_COLLECT  1

typedef struct {
    char        name[IVR_NAME_MAX];
    char        prompt[IVR_PROMPT_MAX];
    int         kind;                 /* IVR_KIND_MENU / IVR_KIND_COLLECT */
    int         initial_timeout_s;    /* 首位超时（缺省 5） */
    int         interdigit_timeout_s; /* 位间超时（缺省 3） */
    int         max_retries;          /* 无输入/未命中重试（缺省 3） */

    /* collect 节点专用：收号完成后转接 prefix + 已收号码
     * （如 prefix="8"，用户输入 1234 → 转 81234；prefix 为空即原样转接） */
    int         collect_min_digits;   /* 最小位数（缺省 1） */
    int         collect_max_digits;   /* 最大位数：满位自动结束（缺省 4） */
    char        collect_terminator;   /* 结束键 '#'/'*'；0 = 无（靠满位/停顿结束） */
    char        collect_prefix[16];   /* 转接目标前缀（可空） */

    /* 收号完成动作：
     *   0 = 直接转接 prefix+号码（缺省）
     *   1 = HTTP 查询后转接：响应体非空→转响应体，否则转兜底 prefix+号码
     *   2 = HTTP 通知后挂断：只发请求，不用响应
     *   3 = HTTP 查询后进入菜单（collect_next_node）：放音并继续采集按键 */
    int         collect_finish;
    char        collect_http_url[IVR_HTTP_URL_MAX]; /* 支持 {digits} 占位，http:// 或 https:// */
    int         collect_http_insecure;  /* 1 = HTTPS 跳过证书校验（自签证书） */

    /* 收号结束后、执行完成动作之前播放的提示音（可空）：
     *   finish=0   → collect_prompt（转接前放音：“正在为您转接”）
     *   finish=1/3 → collect_http_prompt（HTTP 查询前放音；空则回落 collect_prompt）
     *   finish=2   → collect_hangup_prompt（挂断前放音；空则回落 collect_prompt） */
    char        collect_prompt[IVR_PROMPT_MAX];

    /* finish=1（HTTP 查询后转接）/ finish=3（HTTP 查询后进菜单）专用查询前放音 */
    char        collect_http_prompt[IVR_PROMPT_MAX];

    /* finish=2（HTTP 通知后挂断）专用挂断提示音；空 = 回落到 collect_prompt */
    char        collect_hangup_prompt[IVR_PROMPT_MAX];

    /* 转接时是否给主叫放内置回铃音：1=放（缺省），0=不放 */
    int         collect_ringback;

    /* 转接失败处理：失败提示音（可空）+ 跳转节点名（空=挂机）。
     * 只对同步可感知的失败生效（REFER 已发出后的异步拒绝由 b2b 内部回退）。 */
    char        collect_fail_prompt[IVR_PROMPT_MAX];
    char        collect_fail_goto[IVR_NAME_MAX];

    /* collect_finish == 3：HTTP 查询完成后进入的菜单节点 */
    char        collect_next_node[IVR_NAME_MAX];

    ivr_action_t timeout_action;      /* 重试耗尽 */
    ivr_action_t invalid_action;      /* 未命中键（粗骨架同超时处理） */
    ivr_choice_t choices[16];
    int         nchoices;
} ivr_node_t;

typedef struct {
    char      name[IVR_NAME_MAX];
    char      entry[IVR_NAME_MAX];    /* 入口节点名（DB entry_node；缺省 "main"） */
    char      tenant[32];
    ivr_node_t nodes[IVR_NODE_MAX];
    int        n_nodes;
} ivr_profile_t;

/* 媒体动作回调（core 装配到 player；放音为异步，播完 ivr_on_prompt_end） */
typedef struct {
    int  (*play)(void *ud, void *call_key, const char *clip, int loop);
    /* ringback: 1=服务端转接期间向主叫放内置回铃音，0=不放 */
    int  (*transfer)(void *ud, void *call_key, const char *target, int ringback);
    int  (*hangup)(void *ud, void *call_key);      /* 挂机（终态动作/转接失败兜底） */
    int  (*http_get)(void *ud, const char *url, const char *digits,
                     char *target_out, size_t cap); /* 可空，P1 */
    void *ud;
} ivr_ops_t;

typedef struct ivr_sess ivr_sess_t;

int  ivr_session_start(const ivr_profile_t *p, const char *entry,
                       void *call_key, const ivr_ops_t *ops,
                       ivr_sess_t **out);
/* 延迟启动：媒体 relay 未就绪时先建会话，就绪后调 ivr_session_begin 播首节点 */
int  ivr_session_start_pending(const ivr_profile_t *p, const char *entry,
                               void *call_key, const ivr_ops_t *ops,
                               ivr_sess_t **out);
int  ivr_session_begin(ivr_sess_t *s);
void ivr_session_ref(ivr_sess_t *s);   /* +1 引用（glue 执行动作期间保活） */
void ivr_session_end(ivr_sess_t *s);   /* -1 引用，归零时释放 */

/* 收键：返回 1=产生终态动作（转出/挂机），0=仍在菜单，<0=错误/挂断 */
int  ivr_on_dtmf(ivr_sess_t *s, char digit, ivr_action_t *out_act);
/* 超时（时间轮）：按收号阶段判首位/位间超时与重试，输出动作 */
int  ivr_on_timeout(ivr_sess_t *s, ivr_action_t *out_act);
/* 放音结束回调：arm 首位超时；PLAY 终态返回 1 + out_act=HANGUP */
int  ivr_on_prompt_end(ivr_sess_t *s, ivr_action_t *out_act);
/* 执行终态动作（transfer/hangup/play/hangup、voicemail 与 http 降级） */
int  ivr_exec_action(ivr_sess_t *s, const ivr_action_t *act);

/* HTTP 查询结果回填（glue sweep 收到异步结果后调用，resp 可为空）：
 *   返回 1 = out_act 为终态动作（转接/挂断），调用方执行后回收会话；
 *   返回 0 = 已进入下个菜单节点（提示音已启动），调用方需保留会话继续跑；
 *   返回 <0 = 参数错误 */
int  ivr_on_http_result(ivr_sess_t *s, const char *resp, ivr_action_t *out_act);

/* 转接失败回调（glue 执行 TRANSFER 返回错误时调用）：
 *   返回 1 = out_act 为终态动作（通常 HANGUP）；
 *   返回 0 = 已放失败提示音 / 已进入失败跳转节点，会话需保留；
 *   返回 <0 = 参数错误 */
int  ivr_on_transfer_fail(ivr_sess_t *s, ivr_action_t *out_act);

/* 当前缓冲按键串（调试/HTTP 查询参数） */
const char *ivr_digits(const ivr_sess_t *s);

/* Profile 注册表（sync 推送填充 + 执行时查找）。
 * 返回值指向本线程私有快照（同线程连续 4 次查找内有效），长期持有请自行拷贝；
 * ivr_session_start / ivr_session_start_pending 内部已做会话私有深拷贝。 */
const ivr_profile_t *ivr_profile_find(const char *name, const char *tenant);

/* ---- IVR 模块内部通用 JSON 解析工具（公开供单元测试 + 其他模块复用） ----
 * 简化版手写 JSON 解析器：支持字符串值、整数值、顶级数组切分、
 * 嵌套对象/数组跳过。不处理转义字符以外的 JSON 语法。 */

/* 从 json 里找 key 的字符串值，输出到 dst（需预分配 cap）。
 * 成功返回 0，未找到返回 -1。支持转义引号还原。 */
int jstr(const char *json, const char *key, char *dst, size_t cap);

/* 从 json 里找 key 的整数值。缺失或非法返回 dflt。 */
int jint(const char *json, const char *key, int dflt);

/* 从 json 里找第 idx 个顶级数组元素，返回元素起始指针 + 长度。
 * 空数组/越界/格式错误返回 NULL。正确处理 [[...],[...]] 嵌套。 */
const char *jarray_at(const char *json, int idx, size_t *out_len);

/* Web sync 推送入口：完整 IVR 菜单数组 JSON
 * 格式：[{"name":"...","tenant_id":1,"entry_node":"main",
 *         "nodes_json":[{"name":"main","prompt":"...","choices":[...],...}]}]
 * 遍历每条调 ivr_reload_json，填充全局表。 */
int ivr_menus_reload_json(const char *json, char *err, size_t errsz);

/* 底层单 Profile 填充（同 modules/applications/ivr.c 内部 helper） */
int ivr_reload_json(const char *name, const char *tenant,
                    const char *nodes_json, const char *entry_node);

/* 纯计算超时动作（不执行）：1=有终态动作待执行，0=继续等待，<0=错误 */
int  ivr_compute_timeout(ivr_sess_t *s, uint64_t now_ms, ivr_action_t *out_act);
/* 计算 + 立即执行（旧接口，单测/内部使用） */
int ivr_check_timeout(ivr_sess_t *s, uint64_t now_ms);

/* ============================================================================
 * 运行时粘合层（实现：src/mod/dialplans/app_registry.c，apps/dialplan 均为
 * HARD_STATIC 模块，与 media_bridge / b2bua 同二进制）
 *
 *   ivr_glue_on_dtmf        media_bridge 收到 RFC4733 按键时调用：
 *                           分发状态机 → 终态动作（转接/挂机）立即执行 → 回收会话
 *   ivr_glue_call_cleanup   b2bua call_destroy 调用：释放会话（防泄漏/悬垂）
 * 内部 200ms sweep（timer_wheel）负责：等 relay 就绪 → 播首节点提示音 →
 * 检测提示音播完 → 首位/位间超时 → 执行动作。
 * ==========================================================================*/
int  ivr_glue_on_dtmf(void *call_key, char digit);
void ivr_glue_call_cleanup(void *call_key);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_IVR_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
