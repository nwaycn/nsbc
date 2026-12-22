/* 多画面合屏（layout）实现：sws_scale 缩放到格子 + 逐平面贴图
 *
 * 依赖：libavutil / libavcodec / libswscale（头文件包含风格同
 * src/mod/av/av_codec.c）。默认关闭（见下方 NSBC_WITH_FFMPEG），启用时：
 *     if pkg-config --exists libavcodec libavutil libswscale; then
 *       CPPFLAGS += -DNSBC_WITH_FFMPEG=1 \
 *                   $(pkg-config --cflags libavcodec libavutil libswscale)
 *       LDLIBS   += $(pkg-config --libs   libavcodec libavutil libswscale)
 *     fi
 *
 * 热路径约定：
 *   - create 时一次性分配 SwsContext 数组 + 输出临时帧（scratch），
 *     video_mix_frame 内不做 malloc/free；
 *   - 输出帧由调用方提供，只写 linesize 覆盖范围内、且不超出可见区域；
 *   - 每格 sws 上下文由 sws_getCachedContext 缓存，输入尺寸/格式变化时自动重建；
 *   - 无全局状态，每实例自持有全部资源。
 */
/* 编译期开关：视频合屏依赖 FFmpeg 开发包（libavcodec / libavutil / libswscale）。
 *
 * 本模块尚未接入 conf_engine 的 tick，而 media/mix 目录是通配编译，
 * 构建机上没有 FFmpeg 头文件时会导致整个构建中断，因此默认关闭：
 *   - 默认：本文件编译为空翻译单元，不产生任何符号依赖；
 *   - 启用：CPPFLAGS 加 -DNSBC_WITH_FFMPEG=1，并链接
 *           -lavcodec -lavutil -lswscale（参考 src/mod/av 的 pkg-config 写法）。
 */
/* 是否编译合屏实现：以"头文件是否可用"为准，不能依赖项目宏。
 * 现场踩过：mod_av 以 stub 模式构建（未定义 HAVE_FFMPEG）时，
 * video_mixer.c 仍被编进 .so，若按 HAVE_FFMPEG 判断就会退化成空实现，
 * 表现为 "video mixer not available" 且 MCU 永远降级成 SFU。 */
#ifndef NSBC_WITH_FFMPEG
#if defined(__has_include)
#if __has_include(<libavcodec/avcodec.h>) && \
    __has_include(<libswscale/swscale.h>)
#define NSBC_WITH_FFMPEG 1
#else
#define NSBC_WITH_FFMPEG 0
#endif
#elif defined(HAVE_FFMPEG)
#define NSBC_WITH_FFMPEG 1
#else
#define NSBC_WITH_FFMPEG 0
#endif
#endif

/* 头文件必须无条件包含：无 FFmpeg 分支也要用 video_mix_ops_t / NSBC_NOTSUP */
#include "video_mixer.h"

#if NSBC_WITH_FFMPEG

#include "log.h"

#include <libavcodec/avcodec.h>
#include <libavutil/mem.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>

#define VMI_MOD "vmi x"

/* YUV420P 黑电平（limited range） */
#define VMI_BLACK_Y 16
#define VMI_BLACK_UV 128

/* 输出尺寸上限：超过视为参数错误（防一次创建吃掉几百 MB） */
#define VMI_MAX_DIM 4096

/* 布局类型 */
enum {
    VMI_L_GRID2 = 0,   /* grid-2x2：4 格，等分 */
    VMI_L_GRID3,       /* grid-3x3：9 格，等分 */
    VMI_L_15,          /* 1+5：左侧大格 + 右侧 5 小格 */
    VMI_L_SPEAKER      /* speaker：只第 0 路占满一屏 */
};

typedef struct {
    int x, y;   /* 输出帧内偏移（像素，偶数对齐） */
    int w, h;   /* 格子尺寸（偶数对齐） */
} vmi_cell_t;

struct video_mix {
    int out_w;      /* 输出宽（已对齐偶数） */
    int out_h;      /* 输出高（已对齐偶数） */
    int layout;     /* VMI_L_* */
    int ncell;      /* 当前布局格子数 */
    int floor_idx;  /* >=0 时 1+5 的主画面格子；<0 不指定 */

    vmi_cell_t cell[VIDEO_MIX_MAX];          /* 预计算布局 */
    struct SwsContext *sws[VIDEO_MIX_MAX];   /* 每格缓存一个缩放上下文 */

    /* 输出临时帧：单格缩放结果先落这里，再按偏移贴到调用方输出帧，
     * 保证缩放写不越界到相邻格子。按最大格子（整屏）预留。 */
    video_frame_t scratch;
};

static int vmi_even(int v)
{
    return v & ~1;
}

static const char *vmi_layout_name(int layout)
{
    switch (layout) {
    case VMI_L_GRID3:   return "grid-3x3";
    case VMI_L_15:      return "1+5";
    case VMI_L_SPEAKER: return "speaker";
    case VMI_L_GRID2:
    default:            return "grid-2x2";
    }
}

/* 布局名解析：未知名称按 grid-2x2 处理（只告警，不失败） */
static int vmi_parse_layout(const char *layout)
{
    if (layout && strcmp(layout, "grid-3x3") == 0)
        return VMI_L_GRID3;
    if (layout && strcmp(layout, "1+5") == 0)
        return VMI_L_15;
    if (layout && strcmp(layout, "speaker") == 0)
        return VMI_L_SPEAKER;
    if (layout && strcmp(layout, "grid-2x2") != 0)
        llog(LOG_WARN, VMI_MOD, "unknown layout '%s', fallback grid-2x2",
             layout);
    return VMI_L_GRID2;
}

/* 预计算格子矩形。所有尺寸对齐偶数，chroma 平面偏移才能整除。
 * 先算到局部 cells，全部校验通过才提交，切换失败时实例保持原布局。 */
static int vmi_apply_layout(video_mix_t *m, int layout)
{
    const int w = m->out_w;
    const int h = m->out_h;
    vmi_cell_t cells[VIDEO_MIX_MAX];
    int ncell = 0;

    memset(cells, 0, sizeof(cells));

    switch (layout) {
    case VMI_L_GRID3: {
        int cw = vmi_even(w / 3);
        int ch = vmi_even(h / 3);
        if (cw < 2 || ch < 2)
            return NSBC_INVAL;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 3; ++c) {
                vmi_cell_t *cl = &cells[r * 3 + c];
                cl->x = c * cw;
                cl->y = r * ch;
                cl->w = (c == 2) ? (w - 2 * cw) : cw;   /* 最后一列吃余数 */
                cl->h = (r == 2) ? (h - 2 * ch) : ch;
            }
        }
        ncell = 9;
        break;
    }
    case VMI_L_15: {
        int mw = vmi_even(w * 2 / 3);   /* 左侧主画面宽 */
        int sh = vmi_even(h / 5);       /* 右侧小格高 */
        if (mw < 2 || sh < 2 || (w - mw) < 2)
            return NSBC_INVAL;
        cells[0].x = 0;
        cells[0].y = 0;
        cells[0].w = mw;
        cells[0].h = h;
        for (int i = 0; i < 5; ++i) {
            vmi_cell_t *cl = &cells[1 + i];
            cl->x = mw;
            cl->y = i * sh;
            cl->w = w - mw;
            cl->h = (i == 4) ? (h - 4 * sh) : sh;       /* 最后一格吃余数 */
        }
        ncell = 6;
        break;
    }
    case VMI_L_SPEAKER:
        cells[0].x = 0;
        cells[0].y = 0;
        cells[0].w = w;
        cells[0].h = h;
        ncell = 1;
        break;
    case VMI_L_GRID2:
    default: {
        int cw = vmi_even(w / 2);
        int ch = vmi_even(h / 2);
        if (cw < 2 || ch < 2)
            return NSBC_INVAL;
        for (int r = 0; r < 2; ++r) {
            for (int c = 0; c < 2; ++c) {
                vmi_cell_t *cl = &cells[r * 2 + c];
                cl->x = c * cw;
                cl->y = r * ch;
                cl->w = (c == 1) ? (w - cw) : cw;
                cl->h = (r == 1) ? (h - ch) : ch;
            }
        }
        ncell = 4;
        break;
    }
    }

    memcpy(m->cell, cells, sizeof(cells));
    m->ncell = ncell;
    m->layout = layout;
    return NSBC_OK;
}

/* 输出临时帧：create 时分配一次，尺寸覆盖整个输出画面 */
static int vmi_scratch_alloc(video_mix_t *m)
{
    const int ls0 = (m->out_w + 31) & ~31;
    const int ls1 = ((m->out_w / 2) + 31) & ~31;
    const size_t y_size = (size_t)ls0 * (size_t)m->out_h;
    const size_t uv_size = (size_t)ls1 * (size_t)(m->out_h / 2);
    uint8_t *buf = (uint8_t *)av_malloc(y_size + 2 * uv_size);

    if (!buf)
        return NSBC_NOMEM;
    memset(buf, VMI_BLACK_Y, y_size);
    memset(buf + y_size, VMI_BLACK_UV, 2 * uv_size);

    m->scratch.data[0] = buf;
    m->scratch.data[1] = buf + y_size;
    m->scratch.data[2] = buf + y_size + uv_size;
    m->scratch.data[3] = NULL;
    m->scratch.linesize[0] = ls0;
    m->scratch.linesize[1] = ls1;
    m->scratch.linesize[2] = ls1;
    m->scratch.linesize[3] = 0;
    m->scratch.width = m->out_w;
    m->scratch.height = m->out_h;
    m->scratch.format = AV_PIX_FMT_YUV420P;
    return NSBC_OK;
}

video_mix_t *video_mix_create(const char *layout, int out_w, int out_h)
{
    if (out_w < 32 || out_h < 32 || out_w > VMI_MAX_DIM || out_h > VMI_MAX_DIM) {
        llog(LOG_ERR, VMI_MOD, "create: bad size %dx%d", out_w, out_h);
        return NULL;
    }

    video_mix_t *m = (video_mix_t *)calloc(1, sizeof(*m));
    if (!m)
        return NULL;

    m->out_w = vmi_even(out_w);
    m->out_h = vmi_even(out_h);
    m->floor_idx = -1;
    m->scratch.data[0] = NULL;

    if (vmi_apply_layout(m, vmi_parse_layout(layout)) != NSBC_OK) {
        llog(LOG_ERR, VMI_MOD, "create: layout '%s' not fit %dx%d",
             layout ? layout : "", m->out_w, m->out_h);
        video_mix_destroy(m);
        return NULL;
    }
    if (vmi_scratch_alloc(m) != NSBC_OK) {
        llog(LOG_ERR, VMI_MOD, "create: scratch alloc failed for %dx%d",
             m->out_w, m->out_h);
        video_mix_destroy(m);
        return NULL;
    }

    llog(LOG_INFO, VMI_MOD, "create layout=%s out=%dx%d cells=%d",
         vmi_layout_name(m->layout), m->out_w, m->out_h, m->ncell);
    return m;
}

void video_mix_destroy(video_mix_t *m)
{
    if (!m)
        return;
    for (int i = 0; i < VIDEO_MIX_MAX; ++i) {
        if (m->sws[i]) {
            sws_freeContext(m->sws[i]);
            m->sws[i] = NULL;
        }
    }
    av_free(m->scratch.data[0]);
    m->scratch.data[0] = NULL;
    free(m);
}

void video_mix_set_floor(video_mix_t *m, int floor_idx)
{
    if (!m)
        return;
    m->floor_idx = (floor_idx >= 0 && floor_idx < VIDEO_MIX_MAX) ? floor_idx : -1;
}

int video_mix_cell_count(const video_mix_t *m)
{
    return m ? m->ncell : 0;
}

int video_mix_set_layout(video_mix_t *m, const char *layout)
{
    if (!m || !layout)
        return NSBC_INVAL;
    const int want = vmi_parse_layout(layout);
    if (want == m->layout)
        return NSBC_OK;
    if (vmi_apply_layout(m, want) != NSBC_OK) {
        llog(LOG_WARN, VMI_MOD, "set_layout '%s' not fit %dx%d", layout,
             m->out_w, m->out_h);
        return NSBC_INVAL;
    }
    llog(LOG_INFO, VMI_MOD, "set_layout=%s cells=%d", vmi_layout_name(m->layout),
         m->ncell);
    return NSBC_OK;
}

/* 输入下标 → 格子下标映射。-1 表示该格无输入（保持黑底）。
 *   grid/speaker：顺序直填；1+5：大格优先给 floor，其次第 0 路。 */
static void vmi_build_map(const video_mix_t *m, int n, int *map)
{
    for (int i = 0; i < m->ncell; ++i)
        map[i] = -1;

    if (m->layout == VMI_L_15) {
        if (n <= 0)
            return;
        const int big = (m->floor_idx >= 0 && m->floor_idx < n) ? m->floor_idx : 0;
        int k = 1;
        map[0] = big;
        for (int i = 0; i < n && k < m->ncell; ++i) {
            if (i == big)
                continue;
            map[k++] = i;
        }
        return;
    }

    if (m->layout == VMI_L_SPEAKER) {
        /* speaker：单格永远给 floor（自动跟随发言人），
         * 没有 floor 时才退回第 0 路。大房间（>VIDEO_MIX_MAX）用这个布局
         * 只需解码一路，CPU 与大房间 SFU 相当，且观众始终看到主讲人。 */
        map[0] = (n > 0)
                 ? ((m->floor_idx >= 0 && m->floor_idx < n) ? m->floor_idx : 0)
                 : -1;
        return;
    }

    for (int i = 0; i < n && i < m->ncell; ++i)
        map[i] = i;
}

/* 等比适配：在 cw×ch 格子里求最大的偶数 (w,h)，保持输入宽高比 */
static void vmi_fit(int cw, int ch, int sw, int sh, int *pw, int *ph)
{
    int w = cw;
    int h = ch;

    if (sw > 0 && sh > 0) {
        h = (int)((int64_t)cw * (int64_t)sh / (int64_t)sw);
        if (h > ch) {
            h = ch;
            w = (int)((int64_t)ch * (int64_t)sw / (int64_t)sh);
        }
        w = vmi_even(w);
        h = vmi_even(h);
        if (w < 2)
            w = 2;
        if (h < 2)
            h = 2;
        if (w > cw)
            w = cw;
        if (h > ch)
            h = ch;
    }
    *pw = w;
    *ph = h;
}

/* 整帧铺黑：覆盖无输入格子 + letterbox 边条 */
static void vmi_fill_black(video_frame_t *f, int w, int h)
{
    for (int r = 0; r < h; ++r)
        memset(f->data[0] + (size_t)r * (size_t)f->linesize[0], VMI_BLACK_Y,
               (size_t)w);
    for (int p = 1; p <= 2; ++p) {
        for (int r = 0; r < h / 2; ++r)
            memset(f->data[p] + (size_t)r * (size_t)f->linesize[p],
                   VMI_BLACK_UV, (size_t)(w / 2));
    }
}

/* 把 src 左上角 w×h 区域逐平面贴到 dst 的 (x,y)。x/y/w/h 均为偶数。 */
static void vmi_blit(const video_frame_t *src, const video_frame_t *dst,
                     int x, int y, int w, int h)
{
    for (int r = 0; r < h; ++r) {
        memcpy(dst->data[0] + (size_t)(y + r) * (size_t)dst->linesize[0] +
                   (size_t)x,
               src->data[0] + (size_t)r * (size_t)src->linesize[0], (size_t)w);
    }

    const int cw = w / 2;
    const int ch = h / 2;
    const int cx = x / 2;
    const int cy = y / 2;
    for (int p = 1; p <= 2; ++p) {
        for (int r = 0; r < ch; ++r) {
            memcpy(dst->data[p] + (size_t)(cy + r) * (size_t)dst->linesize[p] +
                       (size_t)cx,
                   src->data[p] + (size_t)r * (size_t)src->linesize[p],
                   (size_t)cw);
        }
    }
}

/* 复核输出帧：缓冲就绪 + linesize 足够，避免写越界 */
static int vmi_out_check(const video_mix_t *m, const video_frame_t *out)
{
    if (!out || !out->data[0] || !out->data[1] || !out->data[2])
        return NSBC_INVAL;
    if (out->width > 0 && out->width != m->out_w)
        return NSBC_INVAL;
    if (out->height > 0 && out->height != m->out_h)
        return NSBC_INVAL;
    if (out->linesize[0] < m->out_w)
        return NSBC_INVAL;
    if (out->linesize[1] < m->out_w / 2 || out->linesize[2] < m->out_w / 2)
        return NSBC_INVAL;
    return NSBC_OK;
}

int video_mix_frame(video_mix_t *m, const video_frame_t *const *in, int n,
                    video_frame_t *out)
{
    if (!m || n < 0 || n > VIDEO_MIX_MAX || (!in && n > 0))
        return NSBC_INVAL;
    if (vmi_out_check(m, out) != NSBC_OK) {
        llog(LOG_ERR, VMI_MOD, "frame: bad out buffer (need %dx%d, "
             "ls=%d/%d/%d)", m->out_w, m->out_h,
             out ? out->linesize[0] : 0, out ? out->linesize[1] : 0,
             out ? out->linesize[2] : 0);
        return NSBC_INVAL;
    }

    /* 1. 先整帧铺黑：空位与 letterbox 边条都靠这一步，无输入时输出纯黑帧 */
    vmi_fill_black(out, m->out_w, m->out_h);

    /* 2. 输入 → 格子映射（1+5 按 floor 决定大格归属） */
    int map[VIDEO_MIX_MAX];
    vmi_build_map(m, n, map);

    /* 3. 逐格：等比缩放进 scratch，再按偶数偏移贴到输出帧 */
    for (int c = 0; c < m->ncell; ++c) {
        const int si = map[c];
        if (si < 0 || si >= n || !in[si])
            continue;
        const video_frame_t *src = in[si];
        if (!src->data[0] || src->width <= 0 || src->height <= 0)
            continue;
        if (src->format < 0) {   /* AV_PIX_FMT_NONE：格式未知，无法缩 */
            llog(LOG_WARN, VMI_MOD, "cell=%d src fmt unknown", c);
            continue;
        }

        int bw = 0;
        int bh = 0;
        vmi_fit(m->cell[c].w, m->cell[c].h, src->width, src->height, &bw, &bh);
        const int bx = m->cell[c].x + vmi_even((m->cell[c].w - bw) / 2);
        const int by = m->cell[c].y + vmi_even((m->cell[c].h - bh) / 2);

        /* 缓存上下文：输入尺寸/格式或格子尺寸变化时 sws 内部自动重建 */
        struct SwsContext *sws = sws_getCachedContext(
            m->sws[c], src->width, src->height,
            (enum AVPixelFormat)src->format, bw, bh, AV_PIX_FMT_YUV420P,
            SWS_BILINEAR, NULL, NULL, NULL);
        m->sws[c] = sws;
        if (!sws) {
            llog(LOG_WARN, VMI_MOD, "cell=%d sws init failed src=%dx%d fmt=%d",
                 c, src->width, src->height, src->format);
            continue;
        }

        sws_scale(sws, (const uint8_t *const *)src->data, src->linesize, 0,
                  src->height, m->scratch.data, m->scratch.linesize);
        vmi_blit(&m->scratch, out, bx, by, bw, bh);
    }

    /* 4. 回写描述字段（缓冲仍由调用方持有，本函数不分配） */
    out->width = m->out_w;
    out->height = m->out_h;
    out->format = AV_PIX_FMT_YUV420P;
    return NSBC_OK;
}

/* mod_av 模块 init 调用：把本文件实现注册进核心函数表（主程序不链接
 * FFmpeg，只能经函数表间接调用）。 */
static const video_mix_ops_t g_video_mix_ops = {
    video_mix_create,
    video_mix_destroy,
    video_mix_frame,
    video_mix_set_floor,
    video_mix_set_layout,
    video_mix_cell_count,
};

int video_mixer_install(void)
{
    return video_mix_registry_register(&g_video_mix_ops);
}

#else
/* 未启用合屏实现：保留一个空符号，避免空翻译单元在 -Wpedantic 下告警 */
typedef int nsbc_video_mixer_not_built_t;

/* 无 FFmpeg 时也必须提供该符号（mod_av stub 模式会调用），返回 NOTSUP */
int video_mixer_install(void)
{
    return NSBC_NOTSUP;
}
#endif /* NSBC_WITH_FFMPEG */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
