/* 合屏函数表注册（核心侧，无 FFmpeg 依赖）
 *
 * video_mixer.c 依赖 libavcodec/libswscale，只能编进 mod_av.so；nsbcd
 * 主程序通过本文件维护的函数表间接调用合屏实现。mod_av 未加载（或无
 * FFmpeg）时 get() 返回 NULL，conf_engine 据此判定 MCU 房间类型不可用。
 *
 * 线程模型：注册发生在模块 init/fini（单线程），读取发生在控制面/媒体
 * 线程；用原子指针发布，读侧无需加锁。
 */
#include "video_mixer.h"

static const video_mix_ops_t *g_video_mix_ops;

int video_mix_registry_register(const video_mix_ops_t *ops)
{
    __atomic_store_n(&g_video_mix_ops, ops, __ATOMIC_RELEASE);
    return NSBC_OK;
}

const video_mix_ops_t *video_mix_registry_get(void)
{
    return __atomic_load_n(&g_video_mix_ops, __ATOMIC_ACQUIRE);
}
