#include "mixer.h"

#define VAD_DEFAULT_PER_SAMPLE 200

void mixer_init(mixer_t *m, int count)
{
    if (!m || count <= 0 || count > MIX_MAX_MEMBERS)
        return;
    memset(m, 0, sizeof(*m));
    m->count = count;
    m->vad_per_sample = VAD_DEFAULT_PER_SAMPLE;
    m->hangover = MIX_HANGOVER_FRAMES;
    m->last_speaker = -1;
    m->mode = MIX_MODE_ALL;
    for (int i = 0; i < count; ++i)
        m->members[i].present = 1;
}

void mixer_set_mode(mixer_t *m, int mode)
{
    if (!m)
        return;
    m->mode = (mode == MIX_MODE_SINGLE_TALKER) ? MIX_MODE_SINGLE_TALKER
                                               : MIX_MODE_ALL;
}

static int16_t sat_s16(int32_t v)
{
    if (v > 32767)
        return 32767;
    if (v < -32768)
        return -32768;
    return (int16_t)v;
}

/* 帧绝对能量和，返回 0 表示静音帧 */
static uint64_t frame_energy(const int16_t *p, int frames)
{
    if (!p)
        return 0;
    uint64_t e = 0;
    for (int i = 0; i < frames; ++i)
        e += (uint64_t)(p[i] < 0 ? -p[i] : p[i]);
    return e;
}

int mixer_process(mixer_t *m, const int16_t *const *in, int16_t **out,
                  int frames)
{
    return mixer_process_master(m, in, out, frames, NULL);
}

int mixer_process_master(mixer_t *m, const int16_t *const *in, int16_t **out,
                         int frames, int16_t *master)
{
    if (!m || !in || !out || frames <= 0)
        return -1;

    int n = m->count;
    int active[MIX_MAX_MEMBERS];
    int active_cnt = 0;
    uint64_t energies[MIX_MAX_MEMBERS];

    /* 1. 逐成员 VAD：能量门限 + 在会/静音状态 */
    for (int i = 0; i < n; ++i) {
        energies[i] = 0;
        active[i] = 0;
        if (!m->members[i].present || m->members[i].muted || !in[i])
            continue;
        energies[i] = frame_energy(in[i], frames);
        if (energies[i] >= (uint64_t)m->vad_per_sample * (uint64_t)frames) {
            active[i] = 1;
            active_cnt++;
        }
    }

    /* 2. 活跃说话人：能量最大者 + hangover 保持 */
    int speaker = -1;
    uint64_t best = 0;
    for (int i = 0; i < n; ++i)
        if (active[i] && energies[i] > best) {
            best = energies[i];
            speaker = i;
        }

    if (speaker >= 0) {
        m->last_speaker = speaker;
        m->speaker_hold = m->hangover;
    } else if (m->speaker_hold > 0) {
        m->speaker_hold--;
        speaker = m->last_speaker;
    } else {
        m->last_speaker = -1;
    }

    /* 3. master：全体活跃者混音（含自身），录音用 */
    if (master) {
        int divisor = active_cnt > 0 ? active_cnt : 1;
        for (int k = 0; k < frames; ++k) {
            int32_t sum = 0;
            if (m->mode == MIX_MODE_SINGLE_TALKER && m->last_speaker >= 0 &&
                m->members[m->last_speaker].present &&
                !m->members[m->last_speaker].muted &&
                in[m->last_speaker] != NULL) {
                master[k] = in[m->last_speaker][k];
                continue;
            }
            for (int i = 0; i < n; ++i)
                if (active[i])
                    sum += in[i][k];
            master[k] = sat_s16(sum / divisor);
        }
    }

    /* 4. 每路输出：
     *   ALL           = 其余活跃成员之和按活跃数归一化（去自身音 + 削波保护）
     *   SINGLE_TALKER = 只放最大声者一路（听不到他人叠加底噪） */
    for (int j = 0; j < n; ++j) {
        /* 每路输出分母：除 j 自身外其余活跃发言人数（j 已参与循环排除时
         * 不能按含自己的 active_cnt 衰减，否则 2 人通话互相听到半音量） */
        int divisor = active_cnt - ((m->members[j].present && active[j]) ? 1 : 0);
        if (divisor < 1)
            divisor = 1;
        if (!out[j])
            continue;
        if (!m->members[j].present) {
            memset(out[j], 0, frames * sizeof(int16_t));
            continue;
        }
        if (m->mode == MIX_MODE_SINGLE_TALKER) {
            const int16_t *src = NULL;
            if (m->last_speaker >= 0 && m->last_speaker != j &&
                m->last_speaker < n &&
                m->members[m->last_speaker].present &&
                !m->members[m->last_speaker].muted)
                src = in[m->last_speaker];
            if (src) {
                memcpy(out[j], src, frames * sizeof(int16_t));
            } else {
                memset(out[j], 0, frames * sizeof(int16_t));
            }
            continue;
        }
        for (int k = 0; k < frames; ++k) {
            int32_t sum = 0;
            for (int i = 0; i < n; ++i)
                if (i != j && active[i] && in[i])
                    sum += in[i][k];
            out[j][k] = sat_s16(sum / divisor);
        }
    }

    return speaker;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
