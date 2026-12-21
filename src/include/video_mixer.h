#ifndef NSBC_VIDEO_MIXER_H
#define NSBC_VIDEO_MIXER_H

/* 多画面合屏（会议视频 layout 模式，P3）
 *
 * 职责单一：把最多 9 路解码好的画面按布局缩放拼进同一张输出帧。
 * 不做解码/编码/RTP 组包——输入来自 codec_ops_t.vid_decode（video_frame_t），
 * 输出帧交给 vid_encode。像素格式固定 YUV420P（AV_PIX_FMT_YUV420P，数值 0）；
 * 输入格式由 libswscale 自动转换（NV12/I420/YUYV 等均可）。
 *
 * 依赖：libavutil / libavcodec / libswscale（头文件包含方式同 src/mod/av）。
 * 调用方无需包含 FFmpeg 头文件，本头文件也不暴露 AVPixelFormat。
 *
 * 线程模型：同一实例不可并发调用（会议引擎每房间单线程 tick）；
 * create/destroy 在房间生命周期边界完成，不进媒体热路径。
 */
#include "media_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VIDEO_MIX_MAX 9

typedef struct video_mix video_mix_t;

/* layout: "grid-2x2" / "grid-3x3" / "1+5" / "speaker"（未知按 grid-2x2）
 * out_w/out_h: 输出帧尺寸（如 1280x720），内部会向下对齐到偶数
 * 返回 NULL 表示参数非法（尺寸 < 32 或 > 4096）或内存不足。 */
video_mix_t *video_mix_create(const char *layout, int out_w, int out_h);
void video_mix_destroy(video_mix_t *m);

/* 输出帧缓冲由调用方提供（YUV420P），函数只写不分配。
 * in[] 中为 NULL 的格子填黑（Y=16,U=V=128）。
 * n 为有效输入数（0..VIDEO_MIX_MAX），返回 0 成功，<0 失败。
 * 线程约束：同一实例不可并发调用（引擎每个房间单线程 tick）。
 *
 * 约束与行为：
 *   - out->data[0..2] 必须已就绪，linesize 必须 >= 可见宽（Y: out_w，UV: out_w/2）；
 *   - out->width/height 为 0 或等于本实例输出尺寸（否则 NSBC_INVAL）；
 *   - 成功后由本函数回写 out->width/height/format（不触碰 pts/keyframe）；
 *   - 单格 sws 初始化失败时该格保持黑底并记日志，整帧仍返回成功；
 *   - 输入保持宽高比缩放后居中，四周 letterbox 填黑。 */
int video_mix_frame(video_mix_t *m, const video_frame_t *const *in, int n,
                    video_frame_t *out);

/* floor_idx：<0 表示不放大；>=0 时 1+5 布局把该格放大为主画面
 * （其余输入按顺序填右侧 5 小格；floor 越界时回退第 0 路）。 */
void video_mix_set_floor(video_mix_t *m, int floor_idx);

/* 查询布局格子数（用于判断输出尺寸/日志） */
int video_mix_cell_count(const video_mix_t *m);
/* 运行时切换布局（返回 0 成功） */
int video_mix_set_layout(video_mix_t *m, const char *layout);

/* ---- 函数表注册（核心不链接 FFmpeg 的桥）--------------------------------
 * video_mixer.c 编译进 mod_av.so（依赖 libavcodec/libswscale），主程序只
 * 通过本函数表间接调用，避免 nsbcd 链接 FFmpeg。
 * 注册由 mod_av 的模块 init 完成；返回 NULL 表示当前进程不具备合屏能力
 * （mod_av 未加载 / 无 FFmpeg），此时 MCU 房间类型应报不可用。 */
typedef struct {
    video_mix_t *(*create)(const char *layout, int out_w, int out_h);
    void (*destroy)(video_mix_t *m);
    int  (*frame)(video_mix_t *m, const video_frame_t *const *in, int n,
                  video_frame_t *out);
    void (*set_floor)(video_mix_t *m, int floor_idx);
    int  (*set_layout)(video_mix_t *m, const char *layout);
    int  (*cell_count)(const video_mix_t *m);
} video_mix_ops_t;

/* ops=NULL 表示撤销（模块卸载） */
int video_mix_registry_register(const video_mix_ops_t *ops);
const video_mix_ops_t *video_mix_registry_get(void);

/* video_mixer.c 内的安装入口：mod_av init 调用，把自身实现注册进核心 */
int video_mixer_install(void);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_VIDEO_MIXER_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
