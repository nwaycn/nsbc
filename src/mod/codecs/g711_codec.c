/* G.711 μ-law <→ PCM16 编解码（ITU-T G.711 标准算法） */
#include "g711_codec.h"

const uint8_t g711_ulaw_silence = 0x7F; /* 典型 PCMU 静音值 */

/* μ-law 单样本解码（ITU-T G.711 标准算法，与标准 256 项查表完全一致） */
static int16_t ulaw_to_pcm_sample(uint8_t u)
{
    unsigned v = (unsigned)(uint8_t)(~u);
    int t = (int)(((v & 0x0Fu) << 3) + 0x84u) << ((v & 0x70u) >> 4);
    return (int16_t)((v & 0x80u) ? (0x84 - t) : (t - 0x84));
}

void g711_ulaw_to_pcm16(const uint8_t *in, int16_t *out, size_t n)
{
    for (size_t i = 0; i < n; ++i) out[i] = ulaw_to_pcm_sample(in[i]);
}

/* PCM16 → μ-law 编码（ITU-T G.711 标准算法，ulaw_to_pcm_sample 的逆映射） */
static uint8_t pcm_to_ulaw(int16_t sample)
{
    int mag = (sample < 0) ? -(int)sample : (int)sample;
    int sign = (sample < 0) ? 0x80 : 0x00;   /* μ-law 0x00..0x7F 为负极性，0x80..0xFF 为正极性 */
    if (mag > 32635) mag = 32635;
    int v = mag + 0x84;
    int exp = 7;
    for (int m = 0x4000; exp > 0 && !(v & m); m >>= 1) --exp;
    int mant = (v >> (exp + 3)) & 0x0F;
    return (uint8_t)(~(sign | (exp << 4) | mant));
}

void g711_pcm16_to_ulaw(const int16_t *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; ++i) out[i] = pcm_to_ulaw(in[i]);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
