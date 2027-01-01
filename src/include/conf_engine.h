#ifndef NSBC_CONF_ENGINE_H
#define NSBC_CONF_ENGINE_H

/* 会议媒体引擎（P0 音频 / P2 视频 SFU）
 *
 * 每腿管线：
 *   relay 收 RTP → rec_feed_hook 投递 payload → 解码到 PCM16 8k 单声道
 *   → 每腿 PCM 环 → 20ms tick: mixer_process → 编码 → bridge_send_raw
 *
 * 线程模型：一个全局引擎线程（20ms 周期）遍历所有房间；relay 线程只把
 * payload 投递进无锁环（单生产者/单消费者，满则丢弃最旧样本）。媒体快
 * 路径不做 malloc/free：所有缓冲在 attach 时预分配。
 *
 * 视频：relay 线程在本地媒体（local_media）腿把完整 RTP 包交给引擎。
 *   - sfu/floor：按"显式 floor 或最近一个带视频的说话人"选单一源转发；
 *   - layout（MCU）：独立线程解码各路 → video_mixer 合屏 → 一次编码后
 *     分发给各腿，不占用 20ms 音频 tick。合屏实现由 mod_av 通过函数表
 *     注册（video_mix_registry_*），主程序不链接 FFmpeg。
 */
#include "nsbc_common.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 腿接入会议：bridge_mgr 为 media_bridge 管理器（b2b_core.cfg.media_ud），
 * call_key 为 b2b_call_t*；sdp 为该腿协商 SDP（用于建立 PT→codec 映射）。
 * 成功返回 NSBC_OK；房间不存在/锁定/满员返回对应错误码。 */
int  conf_engine_attach(void *bridge_mgr, void *call_key, const char *tenant,
                        const char *room, const char *ext, const char *pin,
                        const char *sdp, size_t sdp_len, int tx_side,
                        char *err, size_t errsz);

/* 腿离开会议（幂等）。必须在 bridge_release_call 之前调用。 */
void conf_engine_detach(void *call_key);

/* 该 call_key 是否在会议中（热路径用；O(表项数) 线性查表，256 上限） */
int  conf_engine_is_conf(void *call_key);

/* DTMF 处理：媒体线程调用，返回 1=已消费。
 * "*" 先缓存，随后 1..9 组成 "*N" 交给控制面。 */
int  conf_engine_dtmf(void *call_key, char digit);

/* 视频入向（relay 线程，完整 RTP 包）。非视频 PT 直接忽略。 */
void conf_engine_video_in(void *call_key, int side,
                          const uint8_t *rtp, size_t len);

/* 房间录音开关（控制面调用，媒体线程执行）。path 为空时自动生成。 */
/* 停机清理：停 ticker（pthread_join）、摘 rec_feed hook、回收会议腿/MCU/录音。
 * 只能在停机/模块 stop 的普通线程调用（禁止在 reactor/ticker 回调中调用）。 */
void conf_engine_shutdown(void);

int  conf_engine_record(const char *tenant, const char *room, int on,
                        const char *path);

/* 踢人：调用 b2b_terminate(call_key, cause)。 */
int  conf_engine_kick(void *call_key, int cause);

/* 成员静音/视频静音/旁听状态同步（控制面改动后调用，媒体线程无锁读） */
void conf_engine_set_member_flags(void *call_key, int muted, int vmuted,
                                  int deaf);

/* 房间混音模式（0/1=单讲者（默认：谁大声全场听谁）, 2=全员混音） */
void conf_engine_set_mix_mode(const char *tenant, const char *room, int mode);
/* 入会提示音（内置双短音，8k/mono/PCM16）：房间存在即注入提示音缓冲，
 * 所有成员下一 tick 起都能听到。无外部 WAV 依赖。 */
int conf_engine_play_join_tone(const char *tenant, const char *room);

/* 房间类型热切换：voice(none) / sfu(floor 为选源策略) / mcu(layout 合屏)。
 * 对已在会成员即时生效，不挂断、不重协商 SDP。codec/layout 只在 MCU 下使用。
 * 返回 NSBC_OK / NSBC_NOENT（引擎房间尚未创建）/ NSBC_NOTSUP（无 FFmpeg 或
 * 编码器不可用，MCU 不可切）。 */
#define CONF_VIDEO_CAP_SFU  (1u << 0)
#define CONF_VIDEO_CAP_MCU  (1u << 1)
int  conf_engine_video_caps(void);
int  conf_engine_set_video(const char *tenant, const char *room, int on,
                           const char *mode, const char *codec,
                           const char *layout);
/* 同上，但通过 eff 回传"实际生效"的房间类型（voice/sfu/mcu）：
 * MCU 合屏最多 VIDEO_MIX_MAX 格，房间里有视频的成员超过该上限时引擎
 * 自动降级为 SFU（WARN），调用方据此同步配置并告诉 UI，避免出现
 * "配置成 mcu 但实际跑 sfu"的静默不一致。eff 可为 NULL。 */
int  conf_engine_set_video_ex(const char *tenant, const char *room, int on,
                              const char *mode, const char *codec,
                              const char *layout, char *eff, size_t effsz);
/* MCU 单帧可同时合屏的最大路数（=video_mixer 的 VIDEO_MIX_MAX）。 */
int  conf_engine_mcu_capacity(void);

/* 成员媒体状态查询（控制面渲染用；1=命中） */
int  conf_engine_member_state(void *call_key, int *talking, int *video);

/* 该腿出向 SSRC（混音音频 / 视频）。WebRTC 端必须在 answer SDP 里
 * 看到 a=ssrc 与 RTP 头一致，否则按"未声明 SSRC"丢弃媒体。
 * 呼叫不在会/已 detach 返回 0。 */
uint32_t conf_engine_leg_audio_ssrc(void *call_key);
uint32_t conf_engine_leg_video_ssrc(void *call_key);

/* 显式指定 floor（视频只转发该腿）；NULL=恢复自动跟随说话人 */
int  conf_engine_set_floor(void *call_key);

/* 成员换会议：把该腿整体迁移到另一个房间（不重新协商 SIP）。
 * 目标房间不存在时自动创建；房间满返回 NSBC_NOSPC。 */
int  conf_engine_move_leg(void *call_key, const char *tenant,
                          const char *to_room);

/* re-INVITE 后按新 SDP 重建该腿的 PT 映射/转码会话（tx PT 同步更新）。 */
int  conf_engine_refresh_pt(void *call_key, const char *sdp, size_t len);

/* 房间提示音（8k mono PCM16）：控制面调用，媒体线程下一帧开始叠加。 */
int  conf_engine_play_prompt(const char *tenant, const char *room,
                             const int16_t *pcm, size_t samples);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_CONF_ENGINE_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
