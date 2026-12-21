#ifndef NSBC_CONFERENCE_H
#define NSBC_CONFERENCE_H

/* 会议室控制面（REQ-MEET-001~004）
 *
 * 分层：
 *   控制面（本文件 / src/media/conf/conf_room.c）
 *       房间配置、成员表、角色、PIN、锁定、主持人指令、命令渲染。
 *   媒体面（src/include/conf_engine.h / src/media/conf/conf_engine.c）
 *       每腿 PCM 环、混音、编码回送、视频转发。
 *
 * 两者通过 call_key（b2b_call_t*，不透明）关联；控制面不做任何媒体动作，
 * 媒体面不解析房间配置语义。房间配置由 Web 经 `conference.reload` 下发，
 * 成员随呼叫进出。
 */
#include "nsbc_common.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CONF_NAME_MAX    32
#define CONF_PIN_MAX     16
#define CONF_MEMBER_MAX  128
/* 单房间有效成员上限：与媒体面 mixing 槽位 MIX_MAX_MEMBERS(32) 对齐。
 * CONF_MEMBER_MAX 只是成员数组容量，真正允许入会的人数受本常量约束，
 * 避免控制面放行、媒体面 attach 失败的"半接通"状态。 */
#define CONF_ROOM_MEMBER_MAX 32
#define CONF_ROOM_CAP    256
#define CONF_EXT_MAX     32

typedef enum {
    CONF_ROLE_LISTENER = 0,
    CONF_ROLE_GUEST,
    CONF_ROLE_MODERATOR
} conf_role_t;

/* 房间配置（Web 管理面字段与之一一对应） */
typedef struct {
    char        name[CONF_NAME_MAX];
    char        tenant[32];
    char        profile[16];             /* 参数档，默认 default */
    char        pin[CONF_PIN_MAX];        /* 入会 PIN（空=公开） */
    char        mod_pin[CONF_PIN_MAX];    /* 主持人 PIN（空=首位为主持人） */
    int         max_members;
    int         announce_join_leave;      /* 进出播报 */
    int         record_enabled;           /* 允许录音（主持人发起） */
    int         locked;                   /* 锁定后新成员拒绝 */
    int         wait_for_moderator;       /* 无主持人时听等待音乐 */
    int         mix_mode;                 /* 0/1=单讲者（默认） 2=全员混音 */
    int         video;                    /* 1=允许视频（SFU） */
    char        video_mode[8];            /* none / sfu / floor */
    char        audio_codecs[64];         /* 逗号分隔，空=PCMA,PCMU */
    int         enabled;                  /* 0=配置保留但不接受呼入 */
    char        display_name[64];         /* 显示名（播报/面板） */
    char        layout[16];               /* grid-2x2 / grid-3x3 / 1+5 / speaker */
    char        video_codec[8];           /* h264 / h265 / vp8 / vp9 */
    char        welcome_sound[64];        /* 入会提示音（8k mono PCM16 WAV） */
    char        moh_sound[64];            /* 等待音乐 */
    char        record_mode[8];           /* mix（默认）/ none */
} conf_room_t;

typedef struct {
    char        ext[CONF_EXT_MAX];
    void       *call_key;
    conf_role_t role;
    int         muted;         /* 音频静音（自己说不出） */
    int         vmuted;        /* 视频静音 */
    int         deaf;          /* 不接收混音（只听自己？当前用于踢出混音） */
    int         talking;       /* 媒体面刷新：当前说话人 */
    int         video;         /* 媒体面刷新：该腿有视频 */
    uint64_t    joined_ms;
    uint64_t    last_talk_ms;  /* media 面刷新：最后一次成为说话人 */
    uint32_t    ssrc;          /* media 面刷新：该腿音频 SSRC */
    int         video_pt;      /* media 面刷新：该腿视频 PT（-1=无） */
    int         floor;         /* media 面刷新：是否持有视频 floor */
    char        room[CONF_NAME_MAX];
    char        tenant[32];
    int         used;
} conf_member_t;

typedef struct conf_mgr conf_mgr_t;

/* 全局单例（进程内一个会议室管理器，首次调用惰性创建） */
conf_mgr_t *conf_global(void);

/* 房间配置：存在则更新，不存在则追加（Web reload 幂等） */
int  conf_room_upsert(conf_mgr_t *m, const conf_room_t *r);
int  conf_room_remove(conf_mgr_t *m, const char *tenant, const char *name);
const conf_room_t *conf_room_get(conf_mgr_t *m, const char *tenant,
                                 const char *name);
/* 按名字查找（忽略 tenant；Dialplan `conference:<room>` 未带租户时使用） */
const conf_room_t *conf_room_get_by_name(conf_mgr_t *m, const char *name);

/* `conference.reload` 载荷：JSON 数组，字段见 docs/conference.md */
int  conf_rooms_reload_json(const char *json, char *err, size_t errsz);

/* 统一 URL 解析：[conference:]<room>[@<profile>][:<pin>] */
int  conf_url_parse(const char *url, char *room, size_t room_sz,
                    char *profile, size_t profile_sz,
                    char *pin, size_t pin_sz);

/* 入会/离会。out_role 返回实际角色（PIN 决定）。 */
int  conf_room_join(conf_mgr_t *m, const char *tenant, const char *name,
                    const char *ext, const char *pin, void *call_key,
                    int *out_role);
int  conf_room_leave(conf_mgr_t *m, void *call_key);
/* DTMF 主持人指令：cmd 形如 "*1" / "*3"；返回 NSBC_OK 表示已消费 */
int  conf_room_dtmf(conf_mgr_t *m, void *call_key, const char *cmd);
/* 媒体面刷新成员状态（说话人/视频/floor），O(1)；负值表示该字段不变 */
int  conf_room_update_media(conf_mgr_t *m, void *call_key, int talking,
                            int video, int floor);
int  conf_room_find_call(conf_mgr_t *m, void *call_key, conf_member_t *out);

int  conf_member_count(conf_mgr_t *m, const char *tenant, const char *name,
                       int *total, int *moderators);

/* 命令执行（OAM 与 REST 共用）：
 *   argv[0]=conference, argv[1]=<url>, argv[2]=<verb> [args...]
 * 输出渲染到 out（文本表格）。返回 NSBC_OK / 错误码。 */
int  conf_cmd_exec(conf_mgr_t *m, int argc, char **argv,
                   char *out, size_t outsz);
/* `show conferences` 全局摘要（锁内只拷贝摘要，锁外渲染） */
int  conf_show_all(conf_mgr_t *m, char *out, size_t outsz);

/* 主持人唯一性：提升 target 的同时把房间内其他主持人降为 guest。
 * 返回被降级的人数（0 表示无变化）。 */
int  conf_room_set_moderator(conf_mgr_t *m, const char *tenant,
                             const char *room, void *call_key);

/* 成员换会议：从当前房间移出并加入 target_room（不挂断 SIP 腿）。
 * 返回 NSBC_OK / NSBC_NOENT（目标房间不存在）/ NSBC_NOSPC。 */
int  conf_room_transfer(conf_mgr_t *m, void *call_key,
                        const char *target_room);

/* 向房间注入提示音（8k mono PCM16）。pcm 会被复制，调用方无需保留。
 * 用于入会提示音/人数播报；媒体线程 tick 内叠加到混音输出。 */
int  conf_engine_play_prompt(const char *tenant, const char *room,
                             const int16_t *pcm, size_t samples);

/* 会议事件推送（event_bus topic=conference）。
 * type 取 CONF_MEMBER_JOIN/LEAVE/MUTE/MODERATOR/FLOOR/RECORD/DESTROY 等；
 * extra 可为 NULL 或附加 JSON 片段（不含外层花括号）。 */
void conf_event_emit(const char *type, const char *tenant, const char *room,
                     const char *ext, const char *extra);

/* 外呼入会并发计数：acquire 成功返回 0，超过上限返回 NSBC_AGAIN。 */
int  conf_dial_acquire(const char *tenant, const char *room, int limit);
void conf_dial_release(const char *tenant, const char *room);

/* 会议 SDP answer 能力裁剪（文档 §4.3）：
 *   allowed_audio 逗号分隔编码名（如 "PCMA,PCMU,telephone-event"）
 *   allowed_video 允许的视频编码名（"H264"/"H265"/"VP8"/"VP9"，空=删除视频段）
 * 只保留 m= 段内允许的 PT；视频段无可用 codec 或未 offer 时不输出。
 * 返回写入 out 的字节数（含结尾 '\0' 前的内容），<0 表示缓冲不足。 */
int  conf_sdp_filter(const char *in, size_t inlen, const char *allowed_audio,
                     const char *allowed_video, char *out, size_t outsz);

/* 外呼入会回调：由组合根（OAM 命令层）注入，内部用 nsbc_ctx->b2b 发起
 * b2b_originate(conf_room=...)。控制面不直接依赖 b2b_core 装配。 */
typedef int (*conf_dial_fn)(void *ud, const char *tenant, const char *room,
                            const char *uri, const char *role,
                            char *err, size_t errsz);
void conf_set_dial_fn(conf_dial_fn fn, void *ud);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_CONFERENCE_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
