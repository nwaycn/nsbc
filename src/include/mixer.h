#ifndef NSBC_MIXER_H
#define NSBC_MIXER_H

#include "nsbc_common.h"

/* 对应 REQ-MEDIA-MIX-001~003 */
#define MIX_MAX_MEMBERS 32
#define MIX_HANGOVER_FRAMES 5

/* 混音模式（对齐 FreeSWITCH mod_conference）：
 *   ALL            —— 所有活跃说话人求和（默认）
 *   SINGLE_TALKER  —— 等同 energy-level：只放能量最大的那一路 */
enum {
    MIX_MODE_ALL = 0,
    MIX_MODE_SINGLE_TALKER = 1
};

typedef struct {
    int present; /* 是否在会 */
    int muted;   /* 成员静音 */
} mix_member_t;

typedef struct mixer {
    mix_member_t members[MIX_MAX_MEMBERS];
    int count;
    int vad_per_sample; /* 单样本平均绝对能量门限 */
    int hangover;       /* 说话人 hangover 帧数 */
    int mode;           /* MIX_MODE_* */

    int last_speaker;   /* 当前活跃说话人 */
    int speaker_hold;   /* 剩余保持帧 */
} mixer_t;

void mixer_init(mixer_t *m, int count);

/* 切换混音模式（会议房间 reload 时调用，媒体线程无锁读） */
void mixer_set_mode(mixer_t *m, int mode);

/* 处理一帧：
 * in[count]   各路输入，NULL 表示该帧无声；缓冲由外部媒体池管理
 * out[count]  各路独立输出（去除自身声音），缓冲由调用方提供
 * frames      本帧样本数
 * 返回活跃说话人下标，无人说话返回 -1 */
int mixer_process(mixer_t *m, const int16_t *const *in, int16_t **out,
                  int frames);

/* 同 mixer_process，额外的 master 输出为"全体活跃者混音"（含每个说话人
 * 自己的声音，供会议录音使用）。master 可为 NULL。 */
int mixer_process_master(mixer_t *m, const int16_t *const *in, int16_t **out,
                         int frames, int16_t *master);

#endif /* NSBC_MIXER_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
