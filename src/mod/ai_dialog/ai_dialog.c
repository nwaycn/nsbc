/* AI dialog module (optional, MOD_F_DYNAMIC)
 *
 * 纯媒体桥接层（passthrough）：
 *   [1] 媒体抓流    —— bridge_add_rec_feed_hook 挂 B 腿原始 G.711 帧
 *                      → per-call ring buffer (256KB)
 *   [2] 跨 codec 转码 —— 内部统一 PCMA；in_codec 由首帧 RX 动态确定，
 *                      transcode_open/process 跨 PCMA/G729/G722/... 转码
 *   [3] 注入 + 转人工 —— bridge_send_raw 注入 A 腿；b2b_transfer_call 转人工座席
 *
 * ASR / LLM / TTS 全部由外部 ai_agent 承担（经 pass-through API 读写音频流）。
 *
 * 模块分层：
 *   MOD_L_WORKER_READY  —— 早于 signaling FINAL（桥接层已就绪）
 *   非 REQUIRED          —— DYNAMIC 组 dlopen
 *   deps = {"signaling"} —— 桥接层必须先 init
 *
 * nsbc.yaml 配置：
 *   ai_dialog:
 *     enabled: 1
 */

#include "module.h"
#include "cfg.h"
#include "log.h"
#include "media_bridge.h"
#include "media_codec.h"   /* codec layer: transcode_open/process cross-codec transcode (PCMA/PCMU/G729/G722/...) */
#include "g711.h"          /* AI internal format: PCMU/PCMA <-> PCM16 LE 8kHz */
#include "b2bua.h"        /* P0-1: b2b_call_destroy_add + REQ-AI-TRANSFER-001: b2b_transfer_call */
#include "sdp.h"          /* AI_SESSION_OPENED 的 pt_in 需从 A 腿 SDP offer 解析真实 codec PT */
#include "callctrl.h"     /* REQ-AI-TRANSFER-001: CCF_XFER_BLIND */
#include "dp_sleep.h"     /* P0-2: dp_sleep_app_reg() */
#include "app_registry.h" /* P0-2: app_register / app_desc_t */
#include "app_ctx.h"      /* struct nsbc_ctx 完整定义（ctx->cfg）*/
#include "queue.h"        /* REQ-AI-TRANSFER-002: queue:<name> → 选员分机 */
#include "endpoints.h"    /* ep_lookup：判断队列成员是否内部分机 */
#include "location_db.h"  /* loc_query：判断成员当前是否有注册 */
#include "vad_engine.h"   /* REQ-AI-VAD-001: vad_start_for_call / vad_stop_for_call + HPF API */
#include "noise_suppression.h" /* WebRTC NS：上行固定 8kHz，10ms(80样本) 一块 */
#include "obs.h"          /* obs_event (redundant for AI_SESSION — see uDS_client.h below) */
#include "uDS_client.h"   /* ★ AI_SESSION_OPENED/CLOSED go through UDS 'session' topic → calls_tx → /calls/stream SSE */

#include "ai_backend_registry.h"

#include <pthread.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>     /* ENODEV — bridge_send_raw relay 未 latch 时返回此值 */
#include <string.h>
#include <time.h>
#include <unistd.h>

extern bridge_mgr_t *sig_bridge_instance(void);
/* 防御性声明：b2b_call_ref 由主二进制 b2bua.c 提供并以 -Wl,--export-dynamic 导出给本 .so */
extern void b2b_call_ref(b2b_call_t *c);

/* ================================================================== */
/* 配置结构体                                                          */
/* ================================================================== */

typedef struct ai_cfg {
    int enabled;
    /* 只把「客户腿」音频写进 ring（默认 1）。
     * 0 = 老行为（双腿都抓，兼容排查用）；1 = 只喂客户腿，避免 AI 自己的 TTS
     * 从对端回流后被当成用户输入送进 ASR（实测会污染转写结果）。
     * 客户腿 = 1 - tx_leg：呼入(tx_leg=1) → leg 0；单腿外呼(tx_leg=0) → leg 1。*/
    int cust_leg_only;
    /* 送给 ASR 的音频取点（默认 0 = DSP 之后，实际值在 ai_init 里设定）。
     * 0 = ring 吃 AECM+NS(+AGC) 之后的音频（默认，VAD/ASR 同吃一条干净流）；
     * 1 = 取 HPF 之后、AECM/NS/AGC 之前的原始解码 PCM（排查基线 / 回退用）。
     * 历史：早期 DSP 后会满幅削顶，根因是 AGC compressionGain=12dB；
     * 该原因已消除（增益 0dB + 默认不建 AGC），不再需要整链关闭。*/
    int asr_tap;
    /* DSP 链分量开关 —— 仅 asr_tap=0 时生效。
     * 2026-12-27：整链被关掉的历史原因是 AGC(+12dB) 把 G.711 话务顶到满幅削顶；
     * 现在 AGC 压缩增益已降到 0dB，但仍默认不参与 ASR 路径：
     * 免提场景只需要「去回声 + 去噪」，多一级增益只会放大残余噪声。*/
    int dsp_aec;        /* 1 = AECM 回声消除（默认 1，免提回音的唯一解）*/
    int dsp_ns;         /* 1 = WebRTC NS 降噪（默认 1，压风扇/键盘/环境噪声）*/
    int dsp_agc;        /* 1 = WebRTC AGC 真自动增益（默认 1）*/
    /* AGC 参数（仅 dsp_agc=1 生效）。
     * 关键：WebRtcAgc_CalculateGainTable() 里 digCompGaindB 就是增益曲线的
     * 最大压缩增益（maxGain），填 0 等于「最高只到 0dB」——看起来开了 AGC
     * 其实一点不放大。要真自动增益必须给正数，6dB 是温和档：
     *   小音量抬起来，大音量由曲线衰减压到 targetLevelDbfs(-3dBFS)；
     *   不要回到早期的 12dB（G.711 必然过冲削顶）。
     * limiterEnable=1 只是「增益曲线上限」，对突发瞬态仍会过冲，
     * 因此 ai_dsp_near 末尾另有 AI_AGC_CLIP 硬钳位兜底。*/
    int agc_target_dbfs;  /* 默认 3（即 -3dBFS）*/
    int agc_gain_db;      /* 默认 6；建议范围 3~9，硬上限 12 */
    /* AECM 期望的「回声往返延迟」ms：从我们喂 far 参考（发 TTS）到收到回声的间隔，
     * ≈ 2×单向网络时延 + 手机抖动缓冲。AECM 用它决定 farend 历史深度，
     * 配小了就只能补偿很短的回声 → 免提 + 网络场景等于没开 AEC。*/
    int aec_delay_ms;   /* 默认 120 */
    int ns_policy;      /* WebRTC NS 强度：0=Mild(6dB) 1=Low(12dB) 2=Moderate(18dB) 3=High(21dB) */
} ai_cfg_t;

/* ================================================================== */
/* per-call 会话                                                       */
/* ================================================================== */

#define AI_RING_CAP (512 * 1024)   /* 512KB ~16s @ 8kHz PCM16 LE (AI unified format) */

/* ===== per-leg WebRTC DSP（AECM + NS + AGC，固定 8kHz / 10ms=80 样本）=====
 *
 * 只用到 3rd/webrtc 下 aecm.c / agc.c / noise_suppression.c 三个实现。
 * 这里不 include aecm.h / agc.h：那两个头文件会带入 FRAME_LEN / PART_LEN /
 * MAX_DELAY 等宏和一批 static const 表，在 -Wall -Wextra -Werror 下会触发
 * -Wunused-const-variable 直接编译失败。只声明实际用到的符号。 */
extern void    *WebRtcAecm_Create(void);
extern void     WebRtcAecm_Free(void *aecmInst);
extern int32_t  WebRtcAecm_Init(void *aecmInst, int32_t sampFreq);
extern int32_t  WebRtcAecm_BufferFarend(void *aecmInst, const int16_t *farend,
                                        size_t nrOfSamples);
extern int32_t  WebRtcAecm_Process(void *aecmInst, const int16_t *nearendNoisy,
                                   const int16_t *nearendClean, int16_t *out,
                                   size_t nrOfSamples, int16_t msInSndCardBuf);

/* 与 agc.h 的 WebRtcAgcConfig 布局完全一致（int16 / int16 / uint8）*/
typedef struct ai_agc_cfg {
    int16_t targetLevelDbfs;
    int16_t compressionGaindB;
    uint8_t limiterEnable;
} ai_agc_cfg_t;

extern void *WebRtcAgc_Create(void);
extern void  WebRtcAgc_Free(void *agcInst);
extern int   WebRtcAgc_Init(void *agcInst, int32_t minLevel, int32_t maxLevel,
                            int16_t agcMode, uint32_t fs);
extern int   WebRtcAgc_set_config(void *agcInst, ai_agc_cfg_t config);
extern int   WebRtcAgc_AddMic(void *agcInst, int16_t *const *inMic,
                              size_t num_bands, size_t samples);
extern int   WebRtcAgc_Process(void *agcInst, const int16_t *const *inNear,
                               size_t num_bands, size_t samples,
                               int16_t *const *out, int32_t inMicLevel,
                               int32_t *outMicLevel, int16_t echo,
                               uint8_t *saturationWarning);

#define AI_DSP_FRAME      80    /* 10ms @8kHz —— AECM/NS/AGC 统一块长 */
#define AI_AGC_CLIP      30000  /* AGC 之后硬钳位（≈ -0.8dBFS）。WebRTC AGC 的 limiter
                                 * 只约束增益曲线，突发瞬态仍会过冲（历史上出现过
                                 * 峰值 32767/32768 满幅削顶）。这一级是确定性兜底，
                                 * 保证进 G.711 编码前永远留 0.8dB 余量。*/
#define AI_NOISE_GATE     80    /* 噪声门阈值（样本绝对值，80 ≈ -52dBFS），放在 AGC 之前：
                                 * 低于该值的样本直接归零，避免残噪被 AGC 放大成嘶声。
                                 * 阈值刻意取得很低 —— NS 之后仍保留弱辅音（否则丢字头）。*/
#define AI_GATE_PREROLL   6400  /* 800ms @8kHz：静音期预录，VAD 判 SPEECH 时补发。
                                 * 低能量字头（如「不」/b/、/p/ 起音）常被判 SILENCE，
                                 * 200ms 不够覆盖，实测会丢掉首字导致语义反转。*/
#define AI_GATE_HANGOVER  4800  /* 600ms @8kHz：SPEECH 结束后继续放行（防丢字尾）*/
/* 客户腿自动纠正门限：期望的客户腿一帧 RTP 都没有、另一条腿累计到该帧数（≈2s @20ms）
 * 时，判定腿假设反了并切换 —— 保证呼入 / 单腿外呼都能采到客户音频。*/
#define AI_CUST_LEG_LEARN_FRAMES 100u
/* AECM 延迟参数的兜底默认值：**仅当 ai_dialog.aec_delay_ms 配成 0 时使用**。
 * 正常路径走配置默认 120ms（≈ 2×单向网络时延 + 手机抖动缓冲）。
 * AECM 用 msInSndCardBuf 决定 farend 历史深度：bufSizeStart = 3*(delay+10)/40 块，
 * 120ms → ≈9 块（约 90ms）才结束 startup，这也是短 TTS（"好的"）期间回声抑制偏弱的
 * 原因（AECM 固有限制，不是 bug）。放大到 200~300ms 只对跨洲/大抖动链路有意义；
 * 注意：调小这个值只减少启动所需块数、**不会**加快收敛，真实回声延迟仍由
 * AECM 内部的二进制延迟估计器（最长 100×PART_LEN ≈ 800ms）自己搜。*/
#define AI_AECM_DELAY_MS_DEFAULT  120

typedef struct ai_dsp {
    void     *aecm;         /* WebRtcAecm 实例（8kHz）；NULL = 不可用 */
    void     *agc;          /* WebRtcAgc 实例（8kHz adaptive digital）；NULL = 不可用 */
    NsHandle *ns;           /* WebRTC NS 实例（8kHz）；NULL = 不可用 */
    int32_t   mic_level;    /* AGC 虚拟 mic 电平（adaptive digital 初值 127）*/
    int       aec_delay_ms; /* AECM 期望回声往返延迟（init 时从配置快照）*/
    int       far_ever;     /* 是否收到过下行 TTS（没收到过就不跑 AECM）*/
    int       far_pending;  /* 已 BufferFarend 但尚未被 near 消费的 80 样本块数 */
    uint32_t  far_blocks;   /* DIAG：累计喂入 AECM 的 far 块数（0 = 本通没跑过 AECM）*/
    /* DIAG：逐级能量累计（avg|sample|），用于分别量化 AECM / NS / 噪声门 / AGC 的作用 */
    uint64_t  st_aec_sum;   /* AECM 之后（仅 AECM 真跑过的块才累加）*/
    uint64_t  st_aec_samples; /* AECM 真跑过的样本数 —— aec_avg 的分母 */
    uint64_t  st_ns_sum;    /* NS 之后 */
    uint64_t  st_gate_sum;  /* 噪声门之后（AGC 之前）*/
    uint64_t  st_samples;   /* 累计样本数 */
    uint64_t  st_far_sum;   /* DIAG：far 参考累计 |sample| */
    uint64_t  st_far_samples;
} ai_dsp_t;

typedef struct ai_session {
    void     *call_key;
    int       b_leg;
    /* AI 注入方向：bridge_send_raw(call, tx_leg, ...) 内部发往 side = 1-tx_leg。
     * 1 = 普通 B2BUA/local:ai 呼入（AI 视为 B 腿，发回主叫 side 0）；
     * 0 = 单腿 originate 外呼（唯一真实腿是 leg[1]=被叫，必须发往 side 1）。 */
    int       tx_leg;
    /* 客户腿（cust_leg_only 开启时只放行这条腿）。
     * cust_leg_fixed=0 → 每次按 1-tx_leg 现算；自动纠正命中后置 1 固定。
     * rx_frames[leg] 统计每条腿收到的 RTP 帧数（不受 VAD 门控影响），
     * 用于发现"腿假设反了"：期望的客户腿 0 帧、另一条腿持续有帧 → 自动切换，
     * 保证呼入（客户=leg0）与单腿外呼（客户=leg1）都能正常采到音频。*/
    int       cust_leg;
    int       cust_leg_fixed;
    uint32_t  rx_frames[2];
    int       pt_in;                /* 抓进来的 PT（通常 8=PCMA） */
    /* codec layer: internal baseline is PCMA. in_codec resolved from first RX frame
     * （默认 CODEC_PCMA）；rx_tc/tx_tc 是cross-codec transcode sessions, rebuilt on codec change. */
    codec_id_t     in_codec;        /* 主叫实际 codec（CODEC_PCMA/G729/...）*/
    transcode_sess_t *rx_tc;        /* in_codec → PCMA（收流转码）*/
    transcode_sess_t *tx_tc;        /* PCMA → in_codec（发流转码，format=0 用）*/
    codec_sess_t     *tx_pcm16_enc; /* in_codec encoder（format=1，PCM16 raw → in_codec 一次编码）*/
    const codec_ops_t *tx_enc_ops;  /* tx_pcm16_enc 对应的 ops：释放/encode 严格配对，防换 codec 错用新 ops 释放旧句柄 */
    uint32_t  ssrc;                 /* 自己注入用的 SSRC */
    uint16_t  seq;
    uint32_t  ts;
    pthread_t th;
    int       running;
    pthread_mutex_t lock;
    uint8_t   ring[AI_RING_CAP];
    size_t    r_head;
    size_t    r_tail;
    unsigned  ring_wrap_drop;   /* ring 溢出丢最旧的次数（诊断用）*/
    time_t    opened_at;
    int       producer;  /* 外部 producer 模式（第三方 AI 直接喂 tx_audio / 拉 rx_audio）*/

    /* per-leg HPF — same butterworth filter as vad_engine, strips DC + 50Hz mains hum
     * ring buffer previously had no HPF, so ASR fed slightly different audio than VAD detected */
    vad_hpf_t hpf[2];       /* leg 0 + leg 1 独立 HPF 状态 */
    ai_dsp_t  dsp[2];       /* per-leg AECM + NS + AGC（两腿音频状态不能混）*/
    /* DIAG：DSP 前后能量统计（每秒汇总一条，判断敲击/噪声是否被压掉）*/
    uint32_t  dsp_frames[2];
    uint32_t  dsp_pre_sum[2];
    uint32_t  dsp_post_sum[2];
    uint32_t  dsp_pre_max[2];
    uint32_t  dsp_post_max[2];
    /* VAD 门控：非语音不写 ring（不送 ai_agent），带 200ms pre-roll + 200ms hangover */
    int16_t   gate_pre[2][AI_GATE_PREROLL]; /* 静音期预录环形缓冲 */
    size_t    gate_pre_pos[2];
    size_t    gate_pre_fill[2];
    int       gate_hang[2];                 /* 剩余 hangover 样本数 */
    int       gate_on[2];                   /* 1 = 当前放行 */
    uint32_t  gate_drop[2];                 /* DIAG：本秒被门控丢掉的帧数 */

    /* external request to transfer AI session to human agent (blind transfer)
     * 设 transfer_dest + transfer_pending=1 → ai_session_thread 下次循环调
     * b2b_transfer_call 发 REFER + 设置 running=0 让线程退出。 */
    char      transfer_dest[256];
    int       transfer_pending;
    /* 转人工座席通话中挂起：1 → 不抓音（ring 不写）、不接受 TTS 注入，
     * 但会话与线程保留（座席挂机后由 ai_set_producer(call,1) 解除挂起，
     * 同一通呼叫继续服务，历史上下文不丢）。 */
    int       suspended;

    struct ai_session *next;
    struct ai_session *hnext;   /* P1-3：call_key 哈希桶链，替代热路径 O(N) 线性扫描 */
    /* ★ P1-14 会话生命周期治理（引用计数 + 专职 reaper，禁止原地重启线程） */
    b2b_call_t *call_ref;           /* 会话持有的 b2b 呼叫引用，防 call_destroy 后 slab 复用 UAF */
    int         refcnt;             /* 原子：1=线程生命周期；link +1（链表）；reaper +1（回收中） */
    int         linked;             /* 仅持 st->lock 访问：1=当前仍挂在 store 链表/哈希表上 */
    int         closing;            /* 原子：1=正在关闭，禁止复用/媒体写入 */
    int         th_started;         /* 1=pthread_create 已成功启动过线程（reaper 据此决定是否 join） */
    int         reap_queued;        /* 原子 CAS 0→1：保证每个 session 一生只投递 reaper 队列一次 */
    struct ai_session *reap_next;   /* reaper 待 join 队列专用链指针（不混用 next/hnext） */
} ai_session_t;

#define AI_STORE_BUCKETS 256   /* 2 的幂 */

typedef struct ai_store {
    pthread_mutex_t lock;
    ai_session_t   *head;
    /* P1-3：call_key → session 的分片哈希。媒体线程每包查找从 O(会话数) 降到 O(1)。
     * hcount 用原子读作快速判空（无会话时热路径直接返回，不取锁）。 */
    ai_session_t   *htab[AI_STORE_BUCKETS];
    int             hcount;
    int             unloading;   /* 原子：1=正在 fini，入口立即拒绝新建/复用会话 */
    bridge_mgr_t   *bridge;
    void           *bridge_hook;
    ai_cfg_t        cfg;
    struct nsbc_ctx *ctx;   /* 转队列选员需要 ctx->cq_mgr / ctx->loc_db */
} ai_store_t;

static ai_store_t g_ai;
static cfg_t *g_cfg_ptr = NULL;

/* ★ P1-14 专职回收线程（reaper）全局状态：
 * 所有会话线程的 pthread_join 只允许由 reaper 执行，SIP reactor 与媒体线程零阻塞 join。
 * 锁/条件变量用静态初始化器，不随 g_ai memset 重建；g_reap_started 保证不重复创建 reaper。 */
static pthread_mutex_t g_reap_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_reap_cond = PTHREAD_COND_INITIALIZER;
static ai_session_t   *g_reap_head = NULL;
static pthread_t       g_reap_th;
static int             g_reap_started = 0;     /* 仅 ai_init / ai_fini 控制路径读写 */
static int             g_reap_stop = 0;        /* g_reap_lock 保护：排空队列后退出 reaper */
static int             g_reap_shutdown = 0;    /* 原子：fini 超时收尾，晚退出线程不再投 reaper */
static int             g_live_threads = 0;     /* 原子：尚未走完退出收尾的会话线程数 */
static int             g_end_inflight = 0;     /* 原子：正在 ai_on_call_destroy 内的回调数 */
static void           *g_ai_keep_handle = NULL;/* 卸载超时兜底 dlopen 自映射句柄，故意永不 dlclose */

/* modmgr_unload 在 fini 返回后无条件 dlclose，主二进制 b2b_hooks/app_chain 等仍存在
 * 快照后未调用的栈上函数指针；若尚有在飞线程或注册项残留，宁可泄漏一份 dlopen 映射引用
 * 也绝不让执行中的 .so 代码/rodata 被 unmap（不置 MOD_F_CALL_PATH/REQUIRED，保持可 dlopen 加载）。 */
static void ai_keep_self_mapped(const char *why)
{
    if (g_ai_keep_handle) return;
    Dl_info di;
    memset(&di, 0, sizeof(di));
    if (dladdr((void *)&ai_keep_self_mapped, &di) && di.dli_fname && di.dli_fname[0]) {
        void *h = dlopen(di.dli_fname, RTLD_NOW | RTLD_LOCAL);
        if (h) {
            g_ai_keep_handle = h;
            llog(LOG_WARN, "ai", "keep ai_dialog .so mapped via extra dlopen (%s): %s",
                 why ? why : "timeout", di.dli_fname);
        }
    }
}

/* 前向声明：ai_rec_feed 里 pthread_create 要用；ai_session_thread_stub 在文件底部定义 */
static void *ai_session_thread_stub(void *arg);
/* P0-1 / P0-2: ai_init 里注册的两个函数，本文件底部定义 */
static void ai_on_call_destroy(void *call_key, int a_final, void *ud);
static app_rc_t ai_app_exec(app_ctx_t *c, const char *data, void *ud);
/* per-leg WebRTC DSP：session 创建处要调 ai_dsp_init，定义在 bridge hook 段 */
static void ai_dsp_init(ai_dsp_t *d);
static void ai_dsp_free(ai_dsp_t *d);
static void ai_dsp_far(ai_dsp_t *d, const int16_t *buf, size_t n);
static void ai_dsp_near(ai_dsp_t *d, int16_t *buf, size_t n);

/* P0-2: 给 dp app 或全局 hook 共用的 session 查找/创建辅助 */

/*  从 A 腿 SDP offer 解析第一个 audio codec 的 PT。
 * local:ai 模式下 A 腿自答，AI_SESSION_OPENED 事件的 pt_in 不能硬编码 0（PCMU）——
 * 否则 microsip 配 PCMA（pt=8）时，Go agent 会把 PCMA 误判成 PCMU，
 * 导致 TX 编码错乱 / ASR 精度下降。offer 里首个 audio 段的首个 codec 即真实 PT。 */
static int ai_sdp_first_audio_pt(const char *sdp, size_t len)
{
    if (!sdp || len == 0 || !sdp[0]) return 0;

    sdp_t s;
    memset(&s, 0, sizeof(s));
    if (sdp_parse(&s, sdp, len) != NSBC_OK)
        return 0;

    for (int i = 0; i < s.nmedia; ++i) {
        sdp_media_t *m = &s.media[i];
        if (m->port == 0 || m->rejected) continue;
        if (m->type != SDP_M_AUDIO) continue;
        if (sdp_media_build_codecs(&s, m) == NSBC_OK && m->ncodecs > 0)
            return m->codecs[0].pt;
    }
    return 0;
}

static int ai_first_audio_pt(b2b_call_t *call)
{
    if (!call) return 0;
    b2b_leg_t *a = &call->leg[0];
    return ai_sdp_first_audio_pt(a->offer, a->offer_len);
}

/* 单腿 originate（外呼转 AI）：真实腿是 leg[1]（被叫），它没有 A 腿 offer。
 * 接通后远端 SDP 在 leg[1].answer（200 OK）；未带远端 answer 时退回本地
 * 生成的 offer（leg[1].offer），最后才回退 leg[0]。 */
static int ai_originate_audio_pt(b2b_call_t *call)
{
    if (!call) return 0;
    b2b_leg_t *b = &call->leg[1];
    if (b->answer_len && b->answer[0])
        return ai_sdp_first_audio_pt(b->answer, b->answer_len);
    if (b->offer_len && b->offer[0])
        return ai_sdp_first_audio_pt(b->offer, b->offer_len);
    return ai_first_audio_pt(call);
}

/* P1-3：call_key 哈希桶操作。以下 *_locked 后缀表示调用方必须持 st->lock。 */
static unsigned ai_ck_bucket(const void *k)
{
    uintptr_t v = (uintptr_t)k;
    v ^= v >> 7;
    return (unsigned)(v & (AI_STORE_BUCKETS - 1));
}

static ai_session_t *ai_store_find_locked(ai_store_t *st, void *call_key)
{
    for (ai_session_t *s = st->htab[ai_ck_bucket(call_key)]; s; s = s->hnext)
        if (s->call_key == call_key)
            return s;
    return NULL;
}

/* ★ P1-14 引用计数辅助：
 * refcnt 固定来源只有两类——线程生命周期 1 份（创建时置 1，线程退出前最后归还）、
 * store 链表 1 份（link +1，unlink -1）、reaper 回收 1 份（schedule_reap +1，reaper join 后 -1），
 * 以及查找方短暂持有的临时引用（如 ai_rec_feed / ai_send_tx_audio 整段使用期间持 1 份）。
 * 只有 refcnt 归 0 才销毁 mutex 并 free(s)，因此绝不在持 s->lock 时调用 ai_session_unref！ */
static void ai_session_ref(ai_session_t *s)
{
    if (s) __atomic_add_fetch(&s->refcnt, 1, __ATOMIC_RELAXED);
}

static void ai_session_unref(ai_session_t *s)
{
    if (!s) return;
    if (__atomic_sub_fetch(&s->refcnt, 1, __ATOMIC_ACQ_REL) == 0) {
        /* 资源（dsp/transcode/call_ref）已在线程退出路径释放；此处只释放外壳，绝不重复释放 */
        pthread_mutex_destroy(&s->lock);
        free(s);
    }
}

static void ai_session_schedule_reap(ai_session_t *s)
{
    int exp = 0;
    if (!__atomic_compare_exchange_n(&s->reap_queued, &exp, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;   /* CAS 保证最多只有一方投递一次，绝不重复 join */
    pthread_mutex_lock(&g_reap_lock);
    if (!__atomic_load_n(&g_reap_shutdown, __ATOMIC_ACQUIRE)) {
        ai_session_ref(s);   /* reaper 专属引用：pthread_join 完成后由 reaper unref */
        s->reap_next = g_reap_head;
        g_reap_head = s;
        pthread_cond_signal(&g_reap_cond);
    }
    /* g_reap_shutdown==1（fini 超时收尾）：不投队列也不取引用，线程随后的 unref 自释放 s */
    pthread_mutex_unlock(&g_reap_lock);
}

static void *ai_reaper_main(void *arg)
{
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_reap_lock);
        while (!g_reap_head && !g_reap_stop)
            pthread_cond_wait(&g_reap_cond, &g_reap_lock);
        if (!g_reap_head && g_reap_stop) {
            pthread_mutex_unlock(&g_reap_lock);
            break;
        }
        ai_session_t *list = g_reap_head;
        g_reap_head = NULL;
        pthread_mutex_unlock(&g_reap_lock);

        for (ai_session_t *s = list; s; ) {
            ai_session_t *nx = s->reap_next;
            if (s->th_started) {
                /* 在专职 reaper 线程内放心阻塞 join；会话线程绝不自己 join 自己 */
                pthread_join(s->th, NULL);
            }
            ai_session_unref(s);   /* 归还 reaper 那份引用 → 引用归零时 free(s) */
            s = nx;
        }
    }
    return NULL;
}

/* 停止并 join reaper（仅在确认已无存活会话线程或 reaper 队列必然为空的 init 错误路径调用） */
static void ai_reaper_stop_sync(void)
{
    if (!g_reap_started) return;
    pthread_mutex_lock(&g_reap_lock);
    g_reap_stop = 1;
    pthread_cond_broadcast(&g_reap_cond);
    pthread_mutex_unlock(&g_reap_lock);
    pthread_join(g_reap_th, NULL);
    g_reap_started = 0;
    __atomic_store_n(&g_reap_shutdown, 1, __ATOMIC_RELEASE);
}

/* 释放会话级转码/编码/DSP 实例：调用期间在 s->lock 内操作，与持 s->lock 访问这些
 * 字段的 ai_rec_feed / ai_send_tx_audio 互斥。reaper / ai_session_unref 绝不调用本函数。 */
static void ai_session_free_media_res(ai_session_t *s)
{
    pthread_mutex_lock(&s->lock);
    if (s->rx_tc) { transcode_close(s->rx_tc); s->rx_tc = NULL; }
    if (s->tx_tc) { transcode_close(s->tx_tc); s->tx_tc = NULL; }
    if (s->tx_pcm16_enc) {
        const codec_ops_t *ops = s->tx_enc_ops ? s->tx_enc_ops
            : codec_registry_find(s->in_codec != CODEC_NONE ? s->in_codec : CODEC_PCMA);
        if (ops && ops->fini) ops->fini(s->tx_pcm16_enc);
        s->tx_pcm16_enc = NULL;
        s->tx_enc_ops = NULL;
    }
    for (int i = 0; i < 2; i++) {
        ai_dsp_free(&s->dsp[i]);
    }
    pthread_mutex_unlock(&s->lock);
}

static void ai_store_link_locked(ai_store_t *st, ai_session_t *s)
{
    if (s->linked) return;   /* 幂等保护 */
    unsigned b = ai_ck_bucket(s->call_key);
    s->hnext = st->htab[b];
    st->htab[b] = s;
    __atomic_add_fetch(&st->hcount, 1, __ATOMIC_RELAXED);
    s->next = st->head;
    st->head = s;
    s->linked = 1;
    ai_session_ref(s);       /* 链表归属引用：与 ai_store_unlink_locked 严格配对 */
}

static void ai_store_unlink_locked(ai_store_t *st, ai_session_t *s)
{
    if (!s->linked) return;  /* ★ 幂等：不在链表上直接返回，杜绝重复减链表引用 */
    unsigned b = ai_ck_bucket(s->call_key);
    ai_session_t **hp = &st->htab[b];
    while (*hp && *hp != s)
        hp = &(*hp)->hnext;
    if (*hp) {
        *hp = s->hnext;
        __atomic_sub_fetch(&st->hcount, 1, __ATOMIC_RELAXED);
    }
    ai_session_t **pp = &st->head;
    while (*pp && *pp != s)
        pp = &(*pp)->next;
    if (*pp)
        *pp = s->next;
    s->hnext = NULL;
    s->next = NULL;
    s->linked = 0;
    /* 释放链表那份引用（放最后一步，之后绝不再访问 s）：
     * 因线程退出总是先 unlink 再归还线程引用，此处 refcnt 至少还剩线程那 1 份，不会 free(s)。 */
    ai_session_unref(s);
}

/* 调用方必须持 st->lock，返回时仍持 st->lock；失败返回 NULL（已自行清理干净）。 */
static ai_session_t *ai_session_create_new_locked(ai_store_t *st, void *call_key,
                                                  int pt_in, const char *src,
                                                  const char *backend,
                                                  const char *profile)
{
    ai_session_t *s = (ai_session_t *)calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->call_key = call_key;
    s->b_leg = 1;
    s->tx_leg = 1;
    s->pt_in = pt_in;
    /* 用 A 腿协商 PT 直接确定 codec。
     * 原来硬编码 PCMA：开场白在首帧 RX 之前发送，此时 in_codec 仍是默认 PCMA，
     * 于是 RTP 以 pt=8 发出；若对端 SDP 协商的是 PCMU(pt=0)，
     * 话机会因未知 payload type 直接丢弃 → "AI 不说话"。 */
    s->in_codec = CODEC_PCMA;
    if (pt_in >= 0) {
        const codec_ops_t *cops0 = codec_registry_find_pt((int)pt_in, 8000);
        if (cops0) s->in_codec = cops0->id;
    }
    s->ssrc = 0x4E534243 ^ ((uintptr_t)call_key & 0xFFFFFFFFu);
    s->seq = (uint16_t)(rand() & 0xFFFF);
    s->ts = 0;
    s->opened_at = time(NULL);
    pthread_mutex_init(&s->lock, NULL);

    /* ★ 引用初值 = 1（线程生命周期引用，即便线程尚未 pthread_create 也由创建者代持）；
     * ai_store_link_locked 再加链表 1 份变 2。call_ref 绑定呼叫 slab 引用防 UAF。 */
    s->refcnt = 1;
    s->linked = 0;
    s->closing = 0;
    s->reap_queued = 0;
    s->th_started = 0;
    if (call_key && b2b_call_is_alive(call_key)) {
        s->call_ref = (b2b_call_t *)call_key;
        b2b_call_ref(s->call_ref);
    }

    /* per-leg HPF init, 50Hz cutoff / 8kHz mono — same coefficients as vad_engine*/
    vad_hpf_init(&s->hpf[0], 50.0f, 8000.0f);
    vad_hpf_init(&s->hpf[1], 50.0f, 8000.0f);

    /* per-leg WebRTC DSP：AECM(回声消除) + NS(降噪 Mild 6dB) + AGC(数字增益)。
     * 两腿音频状态不能混，各一套实例；某一级创建失败只降级该级，不影响通话 */
    for (int i = 0; i < 2; i++) {
        ai_dsp_init(&s->dsp[i]);
    }
    ai_store_link_locked(st, s);
    llog(LOG_INFO, "ai",
         "session opened call=%p pt=%d via=%s HPF init AECM=%s NS=%s AGC=%s",
         call_key, pt_in, src,
         (s->dsp[0].aecm && s->dsp[1].aecm) ? "on(8k)" : "off",
         (s->dsp[0].ns && s->dsp[1].ns) ? "on(8k,mild)" : "off",
         (s->dsp[0].agc && s->dsp[1].agc) ? "on(8k,0dB)" : "off");

    __atomic_store_n(&s->running, 1, __ATOMIC_RELEASE);
    s->th_started = 1;
    int prc = pthread_create(&s->th, NULL, ai_session_thread_stub, s);
    if (prc != 0) {
        llog(LOG_ERR, "ai", "session opened but pthread_create failed rc=%d (EAGAIN=%d)! thread NOT started", prc, 11);
        /* ★ 启动失败不留僵尸 session 在表里：摘除链表（释放链表引用），自行释放媒体资源、
         * call_ref 与线程那份初始引用后返回 NULL（线程从未启动，无需 join，reaper 不介入）。 */
        s->th_started = 0;
        __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);
        ai_store_unlink_locked(st, s);
        ai_session_free_media_res(s);
        if (s->call_ref) { b2b_call_put(s->call_ref); s->call_ref = NULL; }
        ai_session_unref(s);
        return NULL;
    }
    __atomic_add_fetch(&g_live_threads, 1, __ATOMIC_ACQ_REL);
    llog(LOG_INFO, "ai", "pthread_create OK thread started call=%p tid=%lu", call_key, (unsigned long)s->th);

    /* emit AI_SESSION_OPENED via uds_send_session('session' topic)
     * → UDS data.sock → uds_server.rs → calls_tx.send()
     * → /calls/stream (SSE) → Go SseEventToFrame fallback:
     *   payload["event"]="ai_session_opened" → strings.ToUpper → Domain="AI_SESSION_OPENED" ✅
     * Go agent's aiSessionTracker.markOpened(callID) on receive.
     * Must NOT use obs_event here — obs_event writes to C-internal g_ev ring,
     * web/src has zero subscribers, Go agent would never see it (confirmed
     * by poller.rs comment + grep for calls_tx.send = only uds_server.rs). */
    {
        /* 用 s->call_ref（会话已持有引用，slab 内存不会回收复用）；仅在线程启动成功后发 OPENED */
        b2b_call_t *b2b = s->call_ref;
        /* 呼入/桥接：主叫腿 leg[0] 有 callid；单腿 originate 外呼：只有
         * leg[1]（被叫）有 callid，必须回退到 leg[1] —— 否则事件里是
         * "unknown"，Go agent 的 CALL_ANSWERED/AI_SESSION_OPENED 门控
         * （按 call_id 匹配）永远配不上，外呼就接管不了 AI 对话。 */
        const char *cid = (b2b && b2b->leg[0].callid[0]) ? b2b->leg[0].callid
                        : (b2b && b2b->leg[1].callid[0]) ? b2b->leg[1].callid
                        : "unknown";
        /* in_codec 字段用 pt_in 解析真实 codec_id（PCMA=8 → CODEC_PCMA），
         * 不能直接报 s->in_codec（默认 PCMA，首帧才动态修正）——否则 Go agent
         * 会在 AI_SESSION_OPENED 阶段把 PCMA 误判成 PCMU。 */
        const codec_ops_t *opsc = (pt_in > 0) ? codec_registry_find_pt(pt_in, 8000) : NULL;
        int in_codec_report = opsc ? (int)opsc->id : (int)s->in_codec;
        char sess[448];
        /* backend：拨号规则指定的 ai_backends.name（可空）。
         * Go agent 收到后按名拉取页面配置；为空时用 agent 自己的默认值。
         * profile：命中规则的 sip_profile（internal/external）。路由目标改成
         * local:ai（不带场景名）后，agent 靠 (profile, 被叫号) 自己选场景。 */
        if (backend && backend[0])
            snprintf(sess, sizeof(sess),
                "{\"event\":\"ai_session_opened\",\"call_id\":\"%s\","
                "\"pt_in\":%d,\"in_codec\":%d,\"backend\":\"%s\",\"profile\":\"%s\"}",
                cid, pt_in, in_codec_report, backend, profile);
        else
            snprintf(sess, sizeof(sess),
                "{\"event\":\"ai_session_opened\",\"call_id\":\"%s\","
                "\"pt_in\":%d,\"in_codec\":%d,\"profile\":\"%s\"}",
                cid, pt_in, in_codec_report, profile);
        uds_send_session(sess);
    }
    return s;
}

static ai_session_t *ai_session_find_or_create(ai_store_t *st, void *call_key,
                                               int pt_in, const char *src,
                                               const char *backend,
                                               const char *profile)
{
    for (;;) {
        pthread_mutex_lock(&st->lock);
        if (__atomic_load_n(&st->unloading, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(&st->lock);
            return NULL;
        }
        ai_session_t *s = ai_store_find_locked(st, call_key);
        if (!s) {
            ai_session_t *ns = ai_session_create_new_locked(st, call_key, pt_in, src,
                                                            backend, profile);
            pthread_mutex_unlock(&st->lock);
            return ns;
        }
        int running = __atomic_load_n(&s->running, __ATOMIC_ACQUIRE);
        int closing = __atomic_load_n(&s->closing, __ATOMIC_ACQUIRE);
        if (running && !closing) {
            /* 复用旧 session（仅健康运行中的实例；不再对 running=0 的旧实例原地重启线程） */
            llog(LOG_INFO, "ai", "session found (reuse) call=%p pt=%d running=%d",
                 call_key, pt_in, running);
            pthread_mutex_unlock(&st->lock);
            return s;
        }
        /* ★ 绝不原地重启旧 session 线程：旧线程可能正在退出清理，原地 pthread_create 覆盖
         * s->th 会造成两个线程并发跑在同一 ai_session_t 上。改为摘除旧实例（其退出时自行
         * 投递 reaper 回收），并循环重查新建独立实例（并发创建者会在下轮复用已建好的新实例）。 */
        __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
        ai_store_unlink_locked(st, s);
        pthread_mutex_unlock(&st->lock);
        llog(LOG_INFO, "ai",
             "old session closing (running=%d closing=%d) call=%p → create new instance (no thread restart on old s)",
             running, closing, call_key);
    }
}

/* ================================================================== */
/* bridge 动态 hook 回调（媒体线程）                                    */
/* ================================================================== */

/* ===== per-leg DSP 生命周期与处理 ===== */

static void ai_dsp_init(ai_dsp_t *d)
{
    memset(d, 0, sizeof(*d));
    d->mic_level = 127;   /* WebRtcAgc_Init 在 adaptive digital 下的 mid-point */
    d->aec_delay_ms = g_ai.cfg.aec_delay_ms > 0
                    ? g_ai.cfg.aec_delay_ms : AI_AECM_DELAY_MS_DEFAULT;

    /* AECM：8kHz 窄带回声消除（ai_dialog.dsp_aec=1 才建）*/
    if (g_ai.cfg.dsp_aec) {
        d->aecm = WebRtcAecm_Create();
        if (d->aecm && WebRtcAecm_Init(d->aecm, 8000) != 0) {
            WebRtcAecm_Free(d->aecm);
            d->aecm = NULL;
        }
    }

    /* AGC：adaptive digital，目标 -3dBFS / 压缩增益 0dB / 开 limiter。
     * compressionGaindB 由 12 降到 0（2026-12-26）：G.711 话务本身峰值已到 30k+，
     * +12dB 会把它推到满幅削顶（实测 dump 峰值 32767/32768，听感是噪声），
     * 而录音文件（DSP 之前）同一段清晰可辨。AECM/NS 保留，AGC 不再猛推电平。
     * 2026-12-27：默认不建（dsp_agc=0）—— ASR 路径只要去回声去噪。*/
    if (g_ai.cfg.dsp_agc) {
        int target = g_ai.cfg.agc_target_dbfs;
        int gain   = g_ai.cfg.agc_gain_db;
        /* target=0 语义是 -0dBFS（满幅目标），AGC 会把语音尽量推到满幅反而制造削顶，
         * 所以 0 视为非法值，回落到 -3dBFS。*/
        if (target < 1 || target > 31) target = 3;
        if (gain < 0) gain = 0;
        if (gain > 12) gain = 12;      /* 硬上限：再高 G.711 必削顶 */
        d->agc = WebRtcAgc_Create();
        if (d->agc) {
            ai_agc_cfg_t cfg = { target, gain, 1 /* limiter on：防削顶 */ };
            if (WebRtcAgc_Init(d->agc, 0, 255, 2 /* kAgcModeAdaptiveDigital */, 8000) != 0 ||
                WebRtcAgc_set_config(d->agc, cfg) != 0) {
                WebRtcAgc_Free(d->agc);
                d->agc = NULL;
            }
        }
    }

    /* NS：8kHz，强度由 ai_dialog.ns_policy 决定（默认 1 = 12dB）
     * 免提场景环境噪声（风扇/键盘/街道）用 Mild(6dB) 压不干净，
     * 但 High(21dB) 会把辅音削掉影响识别，默认取中间档。*/
    if (g_ai.cfg.dsp_ns) {
        int policy = g_ai.cfg.ns_policy;
        if (policy < 0 || policy > 3) policy = 1;
        d->ns = WebRtcNs_Create();
        if (d->ns && (WebRtcNs_Init(d->ns, 8000) != 0 ||
                      WebRtcNs_set_policy(d->ns, policy) != 0)) {
            WebRtcNs_Free(d->ns);
            d->ns = NULL;
        }
    }
}

static void ai_dsp_free(ai_dsp_t *d)
{
    if (d->aecm) { WebRtcAecm_Free(d->aecm); d->aecm = NULL; }
    if (d->agc)  { WebRtcAgc_Free(d->agc);   d->agc  = NULL; }
    if (d->ns)   { WebRtcNs_Free(d->ns);     d->ns   = NULL; }
}

/* 求和 |sample|（DIAG 用）*/
static uint64_t ai_sum_abs(const int16_t *b, size_t n)
{
    uint64_t s = 0;
    for (size_t i = 0; i < n; i++) s += (uint64_t)(b[i] < 0 ? -b[i] : b[i]);
    return s;
}

/* 下行（我们发给话机的 TTS）作为 AECM 远端参考。
 * ★ 实例必须与 near 侧同腿：调用方传 s->dsp[far_leg]，
 *   far_leg = cust_leg_fixed ? cust_leg : (1 - tx_leg)，即「客户腿」。
 *   写死 leg 0 只在呼入成立，单腿外呼(cust_leg=1)会让 AECM 永不启用。
 * AECM 只接受 80/160 样本块，不足一块的尾巴丢弃（G.711 帧恒为 160 样本）。*/
static void ai_dsp_far(ai_dsp_t *d, const int16_t *buf, size_t n)
{
    if (!d->aecm || !buf) return;
    for (size_t off = 0; off + AI_DSP_FRAME <= n; off += AI_DSP_FRAME) {
        if (WebRtcAecm_BufferFarend(d->aecm, buf + off, AI_DSP_FRAME) >= 0) {
            d->far_pending++;
            d->far_blocks++;
            d->far_ever = 1;
            d->st_far_sum += ai_sum_abs(buf + off, AI_DSP_FRAME);
            d->st_far_samples += AI_DSP_FRAME;
        }
    }
}

/* 上行 DSP 链：AECM（回声消除）→ NS（降噪）→ 噪声门 → AGC（增益），原地 10ms 一块。 */
static void ai_dsp_near(ai_dsp_t *d, int16_t *buf, size_t n)
{
    static const int16_t silence[AI_DSP_FRAME] = { 0 };

    for (size_t off = 0; off + AI_DSP_FRAME <= n; off += AI_DSP_FRAME) {
        int16_t *frame = buf + off;

        /* AECM：收到过下行 TTS 才启用；没有待消费的远端块时补静音，
         * 保证 far/near 两条流按同一时间轴推进（否则延迟估计会失准）。
         * 注：far/near 是「块数 1:1 配对」而非时间戳对齐 —— 假设发出去的 far
         * 会在后续 near 块上回来；真实回声延迟由 AECM 内部延迟估计器自己搜。*/
        int aec_ran = 0;
        if (d->aecm && d->far_ever) {
            if (d->far_pending > 0) d->far_pending--;
            else WebRtcAecm_BufferFarend(d->aecm, silence, AI_DSP_FRAME);

            int16_t aec_out[AI_DSP_FRAME];
            int delay_ms = d->aec_delay_ms > 0 ? d->aec_delay_ms
                                              : AI_AECM_DELAY_MS_DEFAULT;
            if (WebRtcAecm_Process(d->aecm, frame, NULL, aec_out,
                                   AI_DSP_FRAME, (int16_t)delay_ms) >= 0) {
                memcpy(frame, aec_out, sizeof(aec_out));
                aec_ran = 1;
            }
        }
        /* 只有真的跑过 AECM 才累加，否则 aec_avg 恒等于 pre_avg，
         * 会被误读成「AEC 无效」。判断是否真跑过请看 DIAG 的 aec_blk。*/
        if (aec_ran) {
            d->st_aec_sum     += ai_sum_abs(frame, AI_DSP_FRAME);
            d->st_aec_samples += AI_DSP_FRAME;
        }

        /* NS：Analyze 必须先喂同一块（噪声底估计在 Analyze 内）*/
        if (d->ns) {
            int16_t *band[1] = { frame };
            WebRtcNs_Analyze(d->ns, frame);
            WebRtcNs_Process(d->ns, (const int16_t *const *)band, 1, band);
        }
        d->st_ns_sum += ai_sum_abs(frame, AI_DSP_FRAME);

        /* Noise gate：必须在 AGC 之前 —— 否则 30~50 的残噪会被 AGC 放大到 200+
         * 变成嘶声（实测 pre_max=41 → post_max=257）。*/
        for (size_t i = 0; i < AI_DSP_FRAME; i++) {
            if (frame[i] < AI_NOISE_GATE && frame[i] > -AI_NOISE_GATE) {
                frame[i] = 0;
            }
        }
        d->st_gate_sum += ai_sum_abs(frame, AI_DSP_FRAME);
        d->st_samples += AI_DSP_FRAME;

        /* AGC：AddMic 先统计包络，Process 再按增益表输出（in/out 可同缓冲）。
         * echo 参数：只有「这一块 AECM 真的跑成功了」才置 1，让 AGC 用更保守的
         * 增益（避免把残余回声一起放大）。用 aec_ran 而不是「aecm && far_ever」：
         * Process 失败时回声并未被消掉，但保守增益也无从谈起，语义以实际为准。*/
        if (d->agc) {
            int16_t *mic[1] = { frame };
            int32_t out_level = d->mic_level;
            uint8_t saturation = 0;
            int16_t echo = aec_ran ? 1 : 0;
            WebRtcAgc_AddMic(d->agc, mic, 1, AI_DSP_FRAME);
            if (WebRtcAgc_Process(d->agc, (const int16_t *const *)mic, 1,
                                  AI_DSP_FRAME, mic, d->mic_level, &out_level,
                                  echo, &saturation) == 0) {
                d->mic_level = out_level;
                /* 硬钳位兜底：AGC 的 limiter 只约束增益曲线，对突发瞬态仍会过冲。
                 * 满了就让 G.711 编码器去截，那里是硬削顶（听起来是爆音），
                 * 这里先做一次软余量钳位，代价是 80 次比较。*/
                for (size_t i = 0; i < AI_DSP_FRAME; i++) {
                    if (frame[i] > AI_AGC_CLIP)       frame[i] =  AI_AGC_CLIP;
                    else if (frame[i] < -AI_AGC_CLIP) frame[i] = -AI_AGC_CLIP;
                }
            }
        }
    }
}

/* DIAG：avg|sample|，口径与 vad_engine 的 rms 一致（0..32767）*/
static int32_t ai_rms16(const int16_t *buf, size_t n)
{
    if (!buf || n == 0) return 0;
    uint64_t sum = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = buf[i];
        sum += (uint64_t)(v < 0 ? -v : v);
    }
    return (int32_t)(sum / n);
}

/* DIAG：DSP 前后能量对比，每腿每秒一条（50 帧 @20ms）。
 * 判定方法：
 *   pre_max 有尖峰、post_max 明显下降 → 被 AECM/NS 压掉了；
 *   post_max ≈ pre_max               → 原样进了 ring buffer（即被 ASR 录进去）。
 * 注意：AECM 只消 TTS 回声、NS 是频谱减法，对敲桌子这类宽带瞬态基本无效，
 *       AGC 还会把未被压掉的低电平内容再放大 —— 这条日志就是用来量化这个的。*/
static void ai_dsp_diag(ai_session_t *s, void *call_key, int leg,
                        int32_t pre, int32_t post)
{
    s->dsp_frames[leg]++;
    s->dsp_pre_sum[leg]  += (uint32_t)pre;
    s->dsp_post_sum[leg] += (uint32_t)post;
    if ((uint32_t)pre  > s->dsp_pre_max[leg])  s->dsp_pre_max[leg]  = (uint32_t)pre;
    if ((uint32_t)post > s->dsp_post_max[leg]) s->dsp_post_max[leg] = (uint32_t)post;

    if (s->dsp_frames[leg] < 50) return;

    uint32_t n = s->dsp_frames[leg];
    uint64_t sm = s->dsp[leg].st_samples;
    /* aec_avg 的分母必须是「AECM 真跑过的样本数」，不能用总样本数：
     * 没有 far 参考时 AECM 不跑，用总样本数会把 aec_avg 压小，看起来像"AEC 很有效"。*/
    uint64_t asm_ = s->dsp[leg].st_aec_samples;
    uint32_t aec_avg  = asm_ ? (uint32_t)(s->dsp[leg].st_aec_sum / asm_) : 0;
    uint32_t ns_avg   = sm ? (uint32_t)(s->dsp[leg].st_ns_sum   / sm) : 0;
    uint32_t gate_avg = sm ? (uint32_t)(s->dsp[leg].st_gate_sum / sm) : 0;
    uint64_t fsm = s->dsp[leg].st_far_samples;
    uint32_t far_avg = fsm ? (uint32_t)(s->dsp[leg].st_far_sum / fsm) : 0;
    llog(LOG_INFO, "ai",
         "DIAG dsp call=%p leg=%d pre_avg=%u aec_avg=%u ns_avg=%u gate_avg=%u post_avg=%u"
         " pre_max=%u post_max=%u far=%u far_avg=%u aec_blk=%u gate=%d drop=%u frames=%u",
         call_key, leg,
         s->dsp_pre_sum[leg] / n, aec_avg, ns_avg, gate_avg,
         s->dsp_post_sum[leg] / n, s->dsp_pre_max[leg], s->dsp_post_max[leg],
         s->dsp[leg].far_blocks, far_avg,
         (uint32_t)(s->dsp[leg].st_aec_samples / AI_DSP_FRAME),
         s->gate_on[leg], s->gate_drop[leg], n);
    s->dsp_frames[leg]    = 0;
    s->dsp_pre_sum[leg]   = 0;
    s->dsp_post_sum[leg]  = 0;
    s->dsp_pre_max[leg]   = 0;
    s->dsp_post_max[leg]  = 0;
    s->gate_drop[leg]     = 0;
    s->dsp[leg].st_aec_sum     = 0;
    s->dsp[leg].st_aec_samples = 0;
    s->dsp[leg].st_ns_sum   = 0;
    s->dsp[leg].st_gate_sum = 0;
    s->dsp[leg].st_samples  = 0;
    s->dsp[leg].st_far_sum  = 0;
    s->dsp[leg].st_far_samples = 0;
}

/* ring buffer 写入（持 s->lock 由调用方负责）*/
static void ai_ring_put(ai_session_t *s, const int16_t *pcm, size_t n)
{
    size_t ring_len = n * 2;
    const uint8_t *ring_data = (const uint8_t *)pcm;

    size_t space = (s->r_head >= s->r_tail)
        ? (AI_RING_CAP - s->r_head + s->r_tail - 1)
        : (s->r_tail - s->r_head - 1);
    if (space < ring_len) {
        /*  2026-12-26：丢最旧时读游标必须按「偶数字节」推进。
         * 原先按 (ring_len - space) + 1 任意推进：一旦变成奇数偏移，ring 里后续
         * 所有 16bit 样本整体错位 1 字节 → 送 ASR 的音频全变噪声、峰值恒满幅
         * （实测每段只有开头 200~400ms 与录音对得上、后面全是垃圾）。
         * 这里对齐到 2 字节，并计数告警。*/
        size_t drop = (ring_len - space) + 1;
        if (drop & 1u) drop++;
        if (drop > AI_RING_CAP - 2) drop = AI_RING_CAP - 2;
        s->r_tail = (s->r_tail + drop) % AI_RING_CAP;
        if ((s->r_tail & 1u)) s->r_tail--; /* 双保险：起点永远落在样本边界 */
        if (s->ring_wrap_drop++ < 5) {
            llog(LOG_WARN, "ai",
                 "ring overflow: dropped %zu bytes (tail 对齐到 %zu) call=%p",
                 drop, s->r_tail, s->call_key);
        }
        space = AI_RING_CAP - 1 - ((s->r_head >= s->r_tail)
              ? (s->r_head - s->r_tail)
              : (s->r_tail - s->r_head));
    }
    if (space >= ring_len) {
        /* P2-12：两段 memcpy 替代逐字节写 + 每字节取模。 */
        size_t first = AI_RING_CAP - s->r_head;
        if (first > ring_len) first = ring_len;
        memcpy(&s->ring[s->r_head], ring_data, first);
        if (ring_len > first)
            memcpy(s->ring, ring_data + first, ring_len - first);
        s->r_head += ring_len;
        if (s->r_head >= AI_RING_CAP) s->r_head -= AI_RING_CAP;
    }
}

/* VAD 门控：VAD_STATE_SILENCE 不写 ring（非人声不送 ai_agent）。
 *  - pre-roll：静音期最近 200ms 留在 gate_pre，VAD 判 SPEECH 时按时间顺序补发 → 不丢字头
 *  - hangover：SPEECH 结束后继续放行 200ms → 不丢字尾
 *  - VAD 不可用（未 start / 该 leg 无槽位）→ fail-open 全放行，不影响业务 */
static void ai_gate_push(ai_session_t *s, void *call_key, int leg,
                         const int16_t *pcm, size_t n)
{
    if (n == 0) return;
    if (leg < 0 || leg >= 2) { ai_ring_put(s, pcm, n); return; }

    vad_state_t st = VAD_STATE_SILENCE;
    uint16_t rms = 0;
    int have_vad = (vad_query_for_call(call_key, leg, &st, &rms) == 0);

    if (!have_vad || st != VAD_STATE_SILENCE) {
        if (!s->gate_on[leg]) {
            /* 静音 → 语音：先补发 pre-roll（环形，分两段保持时序）*/
            size_t fill = s->gate_pre_fill[leg];
            if (fill > 0) {
                size_t start = (s->gate_pre_pos[leg] + AI_GATE_PREROLL - fill)
                               % AI_GATE_PREROLL;
                if (start + fill <= AI_GATE_PREROLL) {
                    ai_ring_put(s, &s->gate_pre[leg][start], fill);
                } else {
                    size_t first = AI_GATE_PREROLL - start;
                    ai_ring_put(s, &s->gate_pre[leg][start], first);
                    ai_ring_put(s, &s->gate_pre[leg][0], fill - first);
                }
            }
            s->gate_pre_fill[leg] = 0;
            s->gate_on[leg] = 1;
        }
        s->gate_hang[leg] = AI_GATE_HANGOVER;
        ai_ring_put(s, pcm, n);
        return;
    }

    /* SILENCE：hangover 内继续放行 */
    if (s->gate_on[leg] && s->gate_hang[leg] > 0) {
        s->gate_hang[leg] -= (int)n;
        if (s->gate_hang[leg] < 0) s->gate_hang[leg] = 0;
        ai_ring_put(s, pcm, n);
        return;
    }
    s->gate_on[leg] = 0;
    s->gate_drop[leg]++;

    /* 继续收集 pre-roll（覆盖最旧）*/
    for (size_t i = 0; i < n; i++) {
        s->gate_pre[leg][s->gate_pre_pos[leg]] = pcm[i];
        s->gate_pre_pos[leg] = (s->gate_pre_pos[leg] + 1) % AI_GATE_PREROLL;
        if (s->gate_pre_fill[leg] < AI_GATE_PREROLL) s->gate_pre_fill[leg]++;
    }
}

static void ai_rec_feed(void *ud, void *call_key,
                        const void *payload, size_t len,
                        int leg, int pt)
{
    ai_store_t *st = (ai_store_t *)ud;
    if (!st || !st->cfg.enabled || !call_key ||
        __atomic_load_n(&st->unloading, __ATOMIC_ACQUIRE)) return;

    /*  2026-11-17 修复：两边都抓（leg=0 主叫 + leg=1 被叫）。
     * previously only leg=1 (B side), but SIPp UAS B side sends no RTP -> zero hook invocations.
     * 用户可能在主叫也可能在被叫 —— 两边都进 ring buffer，thread 做 ASR 时拿到完整对话。
     * 注：后续可加 per-leg ring 分区避免 AI 听到自己 TTS 回复，但 demo 模式 ASR 返回空不影响。*/
    (void)leg;  /* 两边都抓 —— 不做 leg 过滤 */

    /*  核心修复（2026-11-17）：全局 hook 只负责喂数据，不自动创建 session。
     * 只有 dialplan 配了 "ai" app（如拨 9999）时 ai_app_exec 才显式创建 session，
     * 避免分机对打、落地呼叫等误进入 AI 管道。
     * 找不到 session → 说明这个 call 没走 AI dialplan → 直接 return，零开销。*/
    /* P1-3：无会话时直接返回，媒体线程热路径不取锁（hcount 原子读作提示）。 */
    if (__atomic_load_n(&st->hcount, __ATOMIC_RELAXED) == 0)
        return;
    pthread_mutex_lock(&st->lock);
    ai_session_t *s = ai_store_find_locked(st, call_key);
    if (s) ai_session_ref(s);   /* 出 st->lock 后持 1 份临时引用：防止会话退出/reaper 提前 free(s) */
    pthread_mutex_unlock(&st->lock);
    if (!s) return;   /* 没有 dialplan ai app 触发 → 跳过 */

    /* 转人工座席通话中：AI 不参与，不写 ring（否则座席挂机恢复后
     * agent 会把人和人之间的对话当成用户输入一起回复）。 */
    if (__atomic_load_n(&s->suspended, __ATOMIC_RELAXED)) {
        ai_session_unref(s);
        return;
    }

    /*  2026-12-26：只抓「客户腿」，过滤掉 AI 自己 TTS 的回流腿。
     * B2BUA 两条腿的 RTP 都会进 rec_feed hook；AI 播给客户的 TTS 会从对端回采
     * （实测一通 68s 通话 B 腿语音 26s ≈ TTS 总时长），双抓会让 ASR 同时"听到"
     * 客户和 AI 自己 → 转写内容与客户录音对不上、VAD 也被 B 腿误触发。
     * 客户腿 = 1 - tx_leg：呼入(tx_leg=1) → leg 0；单腿外呼(tx_leg=0) → leg 1。
     * 兜底：若期望的客户腿一直没有任何 RTP、另一条腿持续有帧（约 2s），说明腿假设反了，
     * 自动纠正并固定，保证两种方向都能正常采集。ai_dialog.cust_leg_only=0 回退老行为。*/
    if (st->cfg.cust_leg_only && leg >= 0 && leg < 2) {
        int cust_leg = s->cust_leg_fixed
            ? s->cust_leg
            : (1 - __atomic_load_n(&s->tx_leg, __ATOMIC_RELAXED));
        uint32_t mine = __atomic_fetch_add(&s->rx_frames[leg], 1, __ATOMIC_RELAXED) + 1;

        if (leg != cust_leg) {
            /* 自动纠正：期望腿一帧都没有，而本腿已累计约 2s（100 帧）→ 腿假设反了 */
            if (!s->cust_leg_fixed &&
                __atomic_load_n(&s->rx_frames[cust_leg], __ATOMIC_RELAXED) == 0 &&
                mine > AI_CUST_LEG_LEARN_FRAMES) {
                s->cust_leg = leg;
                s->cust_leg_fixed = 1;
                llog(LOG_WARN, "ai",
                     "cust_leg 自动纠正为 leg=%d（期望 leg=%d 无任何 RTP，本腿已 %u 帧）call=%p",
                     leg, cust_leg, mine, call_key);
                /* 纠正后放行本帧 */
            } else {
                static unsigned skip_dbg = 0;
                if (skip_dbg++ < 8) {
                    llog(LOG_INFO, "ai",
                         "rec_feed skip non-customer leg=%d (cust_leg=%d) call=%p",
                         leg, cust_leg, call_key);
                }
                ai_session_unref(s);
                return;
            }
        }
    }

    /*   codec layer: static PT maps to codec_id. Dynamic PT (>=96, e.g. Opus) needs SDP rtpmap
     * 建立 per-session 映射（见 media_codec.h），暂不支持 → drop，不污染 ring。 */
    const codec_ops_t *ops = codec_registry_find_pt(pt, 8000);
    if (!ops) {
        llog(LOG_DEBUG, "ai", "rec_feed pt=%d 未注册/动态PT → drop call=%p", pt, call_key);
        ai_session_unref(s);
        return;
    }
    codec_id_t in_codec = ops->id;

    /* P1 defense: clock_rate must be 8kHz (AI internal format is PCM16 LE 8kHz mono)
     * codec_registry_find_pt 完全忽略 clock_rate 参数（被 (void) 吃掉），
     * 所以非 8kHz codec 可能会被误命中 —— 这里显式检查。
     * 允许非 8kHz 但必须走 transcode（transcode 内部做重采样）；
     * 禁止非 8kHz 且 codec 本身就是 G.711 的（不存在，G.711 永远 8kHz）。*/
    if (ops->clock_rate != 8000) {
        /* 非 8kHz：transcode 应该会做重采样，但我们在首次确定 codec 时
         * 打一条 WARN 提醒运维 —— 避免 silent bug（半速/倍速 decode 歪音）*/
        llog(LOG_WARN, "ai", "⚠️ codec %s(pt=%d) clock_rate=%d ≠ 8000 → 依赖 transcode 重采样 call=%p",
             ops->name, pt, ops->clock_rate, call_key);
    }

    /*  AI internal format: PCM16 LE 8kHz mono (NASR ASR / NWAYTTS intermediate)
     * 入站路径：RTP payload → (transcode 非PCMA→PCMA) → g711_alaw_decode → PCM16 → ring buffer
     * 为什么 PCM16？
     *   - PCMA 是 8bit 有损压缩，NASR ASR 喂 PCMA 识别精度差
     *   - PCM16 是完整 16bit 无损，后续 DSP（高通/降噪）也在 PCM16 域做
     *   - ring buffer 每帧字节翻倍（20ms → 320B PCM16 vs 160B PCMA），256KB 够 16s
     *   - Go agent ai_get_rx_audio 直接拿 PCM16 喂 NASR，不用再转 */
    uint8_t tc_buf[2048];
    size_t tc_len = 0;  /* transcode output len */

    /* per-frame PCM16 栈缓冲（20ms @ 8kHz G.711 → 160 samples → 320B PCM16，留 1024 够 60ms） */
    int16_t pcm16_buf[1024];
    size_t pcm16_samples = 0;
    /* G.711 解码器不接收输出容量参数，解码输入必须先钳制到 pcm16_buf 采样数，
     * 否则超长 RTP payload / 转码输出会写穿栈缓冲。*/
    const size_t pcm16_cap = sizeof(pcm16_buf) / sizeof(pcm16_buf[0]);

    /* 写 ring buffer（持 s->lock 保护并发写）；转码+解码都在锁内完成 ——
     * rx_tc 是 per-session 会话，仅在媒体线程单线程访问，无并发。
     * ★ 会话退出清理同样在 s->lock 内释放 rx_tc/dsp，故先查 closing/running 防止用已释放资源。 */
    pthread_mutex_lock(&s->lock);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&s->running, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s->lock);
        ai_session_unref(s);
        return;
    }
    if (in_codec != s->in_codec) {
        /* first resolution / codec change (re-INVITE) -> rebuild RX+TX transcode sessions + PCM16 encoder */
        if (s->rx_tc) { transcode_close(s->rx_tc); s->rx_tc = NULL; }
        if (s->tx_tc) { transcode_close(s->tx_tc); s->tx_tc = NULL; }
        /* 释放旧编码器必须用它创建时的 ops（s->tx_enc_ops），绝不能用新 codec 的 fini */
        if (s->tx_pcm16_enc) {
            if (s->tx_enc_ops && s->tx_enc_ops->fini) s->tx_enc_ops->fini(s->tx_pcm16_enc);
            s->tx_pcm16_enc = NULL;
            s->tx_enc_ops = NULL;
        }
        s->in_codec = in_codec;
        if (in_codec != CODEC_PCMA && in_codec != CODEC_PCMU) {
            /* 只有非 G.711 codec 才走 transcode（G729/G722/Opus → PCMA）
             * G.711 我们直接原生 ulaw/alaw_decode，绕过 transcode 库的 PCMU↔PCMA 转换链
             * —— 那条链在 e77e82e 引入，实测有 bug（PCMU payload 转 PCMA 后 alaw_decode 解歪）。
             * 参考 vad_engine.c L591-593 也是这么做的。 */
            transcode_sess_t *rx = NULL, *tx = NULL;
            if (transcode_open(in_codec, CODEC_PCMA, &rx) == NSBC_OK) s->rx_tc = rx;
            if (transcode_open(CODEC_PCMA, in_codec, &tx) == NSBC_OK) s->tx_tc = tx;
            /* format=1/2 优化：raw PCM16 直接 encode 到 in_codec，跳过中间 PCMA 有损编码 */
            const codec_ops_t *enc_ops = codec_registry_find(in_codec);
            if (enc_ops && (enc_ops->encoder_init || enc_ops->init)) {
                codec_sess_t *enc = NULL;
                int erc = enc_ops->encoder_init ? enc_ops->encoder_init(NULL, &enc)
                                                : enc_ops->init(NULL, &enc);
                if (erc == NSBC_OK && enc) {
                    s->tx_pcm16_enc = enc;
                    s->tx_enc_ops = enc_ops;
                } else if (enc && enc_ops->fini) {
                    enc_ops->fini(enc);
                }
            }
            llog(LOG_INFO, "ai", "transcode init call=%p in=%d→PCMA rx=%p PCMA→in tx=%p pcm16_enc=%p",
                 call_key, (int)in_codec, (void*)s->rx_tc, (void*)s->tx_tc, (void*)s->tx_pcm16_enc);
        } else {
            llog(LOG_INFO, "ai", "rec_feed direct g711 decode codec=%d(%s) call=%p (no transcode)",
                 (int)in_codec, ops->name, call_key);
        }
    }

    if (in_codec == CODEC_PCMU) {
        /* PCMU (pt=0) — 直接原生 ulaw_decode，绕 transcode */
        pcm16_samples = g711_ulaw_decode(payload, len < pcm16_cap ? len : pcm16_cap,
                                         pcm16_buf);
    } else if (in_codec == CODEC_PCMA) {
        /* PCMA (pt=8) — 直接原生 alaw_decode */
        pcm16_samples = g711_alaw_decode(payload, len < pcm16_cap ? len : pcm16_cap,
                                         pcm16_buf);
    } else if (s->rx_tc) {
        /* 非 G.711 codec (G729/G722/Opus) — 先走 transcode → PCMA → alaw_decode */
        size_t out_len = 0;
        int rc = transcode_process(s->rx_tc, payload, len, tc_buf, sizeof(tc_buf), &out_len);
        if (rc != NSBC_OK) {
            pthread_mutex_unlock(&s->lock);
            ai_session_unref(s);
            return;  /* AGAIN/错误：本帧跳过 */
        }
        tc_len = out_len;
        pcm16_samples = g711_alaw_decode(tc_buf, tc_len < pcm16_cap ? tc_len : pcm16_cap,
                                         pcm16_buf);
    } else {
        llog(LOG_WARN, "ai", "⚠️ rec_feed codec=%d(%s) 既不是 G.711 也没 rx_tc → drop call=%p",
             (int)in_codec, ops ? ops->name : "?", call_key);
        pthread_mutex_unlock(&s->lock);
        ai_session_unref(s);
        return;
    }

    /* P0: HPF strips DC offset and 50Hz mains hum
     * ring buffer previously had no HPF, so ASR fed slightly different audio than VAD detected
     * 现在两边都用同一份 HPF 系数，ASR 吃到干净音频 */
    /*  2026-12-26：送 ASR 的这一路先预衰减 1.2dB（×0.87）。
     * 实测客户 G.711 话务本身就贴着满幅（A 腿录音峰值 32256/32768），
     * HPF 的滤波过冲会再抬 0.5~1dB，直接把 2%~10% 的样本顶死在 32767/32768。
     * 削顶后的音频听感是噪声、识别率明显下降。只影响 ring（送 ASR），
     * 不改通话、不改录音文件。*/
    if (pcm16_samples > 0) {
        const float atten = 0.87f;
        for (size_t i = 0; i < pcm16_samples; i++) {
            pcm16_buf[i] = (int16_t)((float)pcm16_buf[i] * atten);
        }
    }

    if (pcm16_samples > 0 && leg >= 0 && leg < 2) {
        vad_hpf_process(&s->hpf[leg], pcm16_buf, pcm16_samples);
    }

    /* 上行 DSP：AECM 回声消除 → NS 降噪 → AGC 数字增益（per-leg，8kHz/10ms 一块）
     * 放在 HPF 之后，让 AEC/AGC 处理的是已去直流和工频干扰的信号。
     * 原先手写的 peak-normalization AGC 已由 WebRTC AGC 取代（避免双重增益）。 */
    int32_t dsp_pre = 0, dsp_post = 0;
    if (pcm16_samples > 0) dsp_pre = ai_rms16(pcm16_buf, pcm16_samples);
    /* asr_tap=0（默认）：ring 吃 AECM+NS(+AGC) 之后的音频 —— 免提回音、环境噪声
     *   在这里被压掉，VAD 与 ASR 看到的是同一条干净流。
     * asr_tap=1：跳过整链，ring 直接吃 HPF 后的原始 PCM（老行为，排查基线用）。
     * 历史教训：当初整链被关掉是因为 AGC(+12dB) 在 TTS 播放期把客户语音推到满幅削顶；
     *   该原因已由「AGC 压缩增益 0dB + 默认不建 AGC」消除，AEC/NS 本身不放大电平。*/
    if (pcm16_samples > 0 && leg >= 0 && leg < 2 && st->cfg.asr_tap == 0) {
        ai_dsp_near(&s->dsp[leg], pcm16_buf, pcm16_samples);
    }

    /* DIAG：DSP 前后能量（每秒一条）——判断敲击/环境噪声是真被压掉还是原样进了 ASR */
    if (pcm16_samples > 0 && leg >= 0 && leg < 2) {
        dsp_post = ai_rms16(pcm16_buf, pcm16_samples);
    }

    /* VAD 门控：非人声（SILENCE）不写 ring → 不送 ai_agent；
     * 200ms pre-roll 防丢字头，200ms hangover 防丢字尾 */
    ai_gate_push(s, call_key, leg, pcm16_buf, pcm16_samples);

    if (pcm16_samples > 0 && leg >= 0 && leg < 2) {
        ai_dsp_diag(s, call_key, leg, dsp_pre, dsp_post);
    }

    pthread_mutex_unlock(&s->lock);
    ai_session_unref(s);   /* 归还本帧临时引用（必须先解锁 s->lock 再 unref） */
}

/* ================================================================== */
/* Pass-through public API for third-party AI to read/write audio     */
/* ================================================================== */

/* AI 模块架构分层：
 *   ┌──────────────────────────────────────────────────────────┐
 *   │ ai_dialog 模块（本文件，C 核心媒体管道层）                  │
 *   │   • ai_rec_feed hook → ring buffer 入队                   │
 *   │   • ring buffer ← ai_get_rx_audio（第三方 AI 读用户语音）    │
 *   │   • ai_send_tx_audio（第三方 AI 写回复） → bridge_send_raw → A 腿 │
 *   │   • ai_request_transfer → b2b_transfer_call（转人工座席）     │
 *   │   • 纯媒体桥接：抓流 + ring buffer + 跨 codec 转码 + 注入 + 转人工     │
 *   └──────────────────────────────────────────────────────────┘
 *   ┌──────────────────────────────────────────────────────────┐
 *   │ 外部 AI（第三方 Python/Go/Rust agent，跑在 nsbc-web 侧车或独立进程） │
 *   │   • HTTP / UDS 订阅 nsbc 事件 → 知道哪通电话要接管            │
 *   │   • ai_get_rx_audio 拉用户语音 → ASR（本地 Whisper/云端）      │
 *   │   • LLM 对话管理（function call / 多轮上下文 / 知识库检索）      │
 *   │   • TTS（云或本地 VITS/GPT-SoVITS）                         │
 *   │   • ai_send_tx_audio 推回复 → 用户听                         │
 *   │   • ai_request_transfer → b2b_transfer_call（复杂意图识别到转人工）│
 *   └──────────────────────────────────────────────────────────┘
 *
 * 为什么这么分：
 *   - C 核心只做媒体桥接（ring buffer + bridge_send_raw），ASR/LLM/TTS 都在外部
 *   - 第三方 AI 想用什么 ASR/LLM/TTS 都能接（OpenAI / 本地 Ollama / 火山引擎 / 腾讯云）
 *   - 转人工座席是 B2BUA 业务层能力，留在 C 核心（b2b_transfer_call 已实现）
 *
 * 音频格式约定：
 *   - RX（用户→AI）：PCMA 8kHz，每次 ai_rec_feed 入队的是完整 RTP 载荷（通常 160 字节 / 20ms）
 *   - TX（AI→用户）：PCMA 8kHz 原始字节（**调用方必须喂 PCMA，本模块不管 codec 转换**），
 *     bridge_send_raw 按 RTP 节奏注入 —— codec 转换已模块化嵌入（media_bridge 只管 RTP 封装 + sendto）
 *   - 缓冲区大小：256KB（≈32s @ 8kHz PCMA）
 */

/* 外部 producer 模式启动 session（绕过 dp ai app，直接让外部 AI 接管音频）
 *
 * call_key:   b2b_call_t*（不透明指针）
 * producer:   1 = 外部 AI 喂 tx_audio（producer 模式，直接接管音频）
 *             0 = 默认（纯媒体桥接，无内部管道）
 * 返回：NSBC_OK / NSBC_NOENT（没 session）/ NSBC_INVAL */
/* VAD 启停跨会话代次保护：g_vad_ops_lock 串行化本模块全部 VAD start/stop，
 * 并在短暂持 g_ai.lock 核对 store 当前归属后才调底层按 call_key 硬启停的接口。
 * 彻底消除旧会话退出时 vad_stop_for_call 误杀同 call_key 新会话 VAD 的竞态。
 * 锁序固定 g_vad_ops_lock -> g_ai.lock（持本锁时只短暂查表，不调外部回调）。 */
static pthread_mutex_t g_vad_ops_lock = PTHREAD_MUTEX_INITIALIZER;

static void ai_vad_start_guarded(ai_session_t *s)
{
    void *ck = NULL;
    int valid = 0;
    pthread_mutex_lock(&g_vad_ops_lock);
    pthread_mutex_lock(&g_ai.lock);
    ck = s->call_key;
    valid = (ai_store_find_locked(&g_ai, ck) == s) &&
            s->producer == 1 &&
            !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_ai.lock);
    int rc = -1;
    if (valid)
        rc = vad_start_for_call(ck, 3 /* leg_mask=3 双腿：bit0=A, bit1=B */, 0 /* 默认阈值 */);
    pthread_mutex_unlock(&g_vad_ops_lock);
    if (valid)
        llog(rc == 0 ? LOG_DEBUG : LOG_WARN, "ai",
             "vad_start_for_call call=%p (auto by producer=1) rc=%d", ck, rc);
}

static void ai_vad_stop_guarded(ai_session_t *s, int on_thread_exit)
{
    void *ck = NULL;
    int can_stop = 0;
    pthread_mutex_lock(&g_vad_ops_lock);
    pthread_mutex_lock(&g_ai.lock);
    ck = s->call_key;
    ai_session_t *cur = ai_store_find_locked(&g_ai, ck);
    if (on_thread_exit) {
        /* 线程退出：调用方已先摘除 s；仅当 store 已无其它同 call_key 会话时才停 VAD */
        can_stop = (cur == NULL);
    } else {
        /* producer=0 主动停：仅当本 s 仍是 store 当前归属会话时才有权停 */
        can_stop = (cur == s);
    }
    pthread_mutex_unlock(&g_ai.lock);
    if (can_stop) {
        int rc = vad_stop_for_call(ck);
        if (rc != 0)
            llog(LOG_WARN, "ai", "vad_stop_for_call call=%p rc=%d", ck, rc);
    }
    pthread_mutex_unlock(&g_vad_ops_lock);
}

int ai_set_producer(void *call_key, int producer)
{
    if (!call_key) return NSBC_INVAL;
    pthread_mutex_lock(&g_ai.lock);
    ai_session_t *s = ai_store_find_locked(&g_ai, call_key);
    if (!s) { pthread_mutex_unlock(&g_ai.lock); return NSBC_NOENT; }
    ai_session_ref(s);   /* 出锁后调 VAD 启停 helper 期间保活 s */
    pthread_mutex_lock(&s->lock);
    int old_producer = s->producer;
    int closing = __atomic_load_n(&s->closing, __ATOMIC_ACQUIRE);
    s->producer = (producer && !closing) ? 1 : 0;
    /* producer=1 是"恢复到 AI 服务"的信号（AI 转人工座席挂机后由 b2bua 调）：
     * 解除挂起，让 ring/注入/VAD 重新工作。 */
    int was_suspended = 0;
    if (producer && !closing && s->suspended) {
        was_suspended = 1;
        s->suspended = 0;
    }
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_unlock(&g_ai.lock);
    llog(LOG_INFO, "ai", "ai_set_producer call=%p producer=%d%s", call_key,
         producer, was_suspended ? " (resume: 解除转人工挂起)" : "");

    /* producer mode auto-starts/stops VAD monitoring（代次保护：绝不误改新会话 VAD） */
    if (producer && !old_producer) {
        ai_vad_start_guarded(s);
    } else if (!producer && old_producer) {
        ai_vad_stop_guarded(s, 0);
    }
    ai_session_unref(s);
    return NSBC_OK;
}

/* 第三方 AI 拉取用户语音 —— AI 内部统一 PCM16 LE 8kHz mono
 *
 * call_key:    b2b_call_t*
 * out_buf:     调用方缓冲区（至少 out_max_len 字节）
 * out_max_len: 最多读多少字节（建议 320 的整数倍 = 20ms PCM16 @ 8kHz）
 * 返回：实际读取的字节数（0 = ring buffer 空 / 无 session / session 未启动）
 *
 * ring buffer 存 PCM16 LE 8kHz mono（由 ai_rec_feed 的 g711_alaw_decode 入队），
 * 每 20ms 帧 = 160 samples = 320 bytes。NASR ASR 直接喂此 PCM16，
 * 不再走 PCMA→PCM16 有损转换。 */
size_t ai_get_rx_audio(void *call_key, uint8_t *out_buf, size_t out_max_len)
{
    if (!call_key || !out_buf || out_max_len == 0) return 0;
    out_max_len &= ~(size_t)1;   /* PCM16 必须整样本：奇数长度会让 ring 游标错半个样本 */
    if (out_max_len == 0) return 0;
    pthread_mutex_lock(&g_ai.lock);
    ai_session_t *s = ai_store_find_locked(&g_ai, call_key);
    if (!s || !__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&g_ai.lock);
        return 0;
    }

    pthread_mutex_lock(&s->lock);
    pthread_mutex_unlock(&g_ai.lock);   /* 避免死锁：g_ai.lock → s->lock 已按顺序 */

    size_t n = 0;
    while (n < out_max_len && s->r_head != s->r_tail) {
        out_buf[n++] = s->ring[s->r_tail];
        s->r_tail = (s->r_tail + 1) % AI_RING_CAP;
    }
    pthread_mutex_unlock(&s->lock);
    return n;
}

/* 第三方 AI 推送回复音频给用户 —— REQ-AI-MEDIA-001 Pass-through
 *
 * call_key:  b2b_call_t*（不透明指针）
 * data:      按 format 解释（见下）
 * len:       字节数
 * format:    音频格式标识
 *   0 = PCMA 8kHz（legacy，经 transcode PCMA→in_codec）
 *   1 =  PCM16 LE 8kHz mono（AI 内部统一格式，一次 encode 到 in_codec）
 *   2 = PCMA 8kHz（legacy）
 * 返回：NSBC_OK / NSBC_NOENT / NSBC_INVAL / NSBC_AGAIN
 *
 * AI 内部统一格式 = PCM16 LE 8kHz mono：
 *   RX：ai_rec_feed → g711_alaw_decode → ring buffer 存 PCM16 → ai_get_rx_audio 拿 PCM16
 *   TX：外部 AI agent 喂 PCM16 (format=1) → C 侧 codec.encode() 一次 → bridge_send_raw
 * 为什么 PCM16？NASR ASR / NWAYTTS 都是 16bit 中间格式，PCMA 8bit 有损编码会直接降低识别精度。
 * Go agent ai_agent_daemon 所有音频传递用 format=1，cross-codec encoding handled by C side codec layer. */
int ai_send_tx_audio(void *call_key, const uint8_t *data, size_t len, int format)
{
    if (!call_key || !data || len == 0) return NSBC_INVAL;

    pthread_mutex_lock(&g_ai.lock);
    ai_session_t *s = ai_store_find_locked(&g_ai, call_key);
    if (!s) { pthread_mutex_unlock(&g_ai.lock); return NSBC_NOENT; }
    /* ★ 生命周期修复：在 g_ai.lock 内先拿 s->lock（与 ai_get_rx_audio 一致），
     * 消除原代码先放 g_ai.lock 再锁 s->lock 之间 s 被退出清理/reaper free 的 UAF 窗口。 */
    pthread_mutex_lock(&s->lock);
    ai_session_ref(s);   /* 在 g_ai.lock/s->lock 内取引用：出锁期间保证 s 外壳内存始终有效 */
    pthread_mutex_unlock(&g_ai.lock);

    /* 读 session 字段用 s->lock —— 与 ai_rec_feed 更新 in_codec/rx_tc/tx_tc 同一把锁，
     * 避免 codec 重建（re-INVITE）与 TX 转码的并发竞态。（s->lock 已在上方 g_ai.lock 内持有） */
    int ret = NSBC_OK;
    if (!__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) || s->suspended) {
        pthread_mutex_unlock(&s->lock);
        ret = NSBC_NOENT;
        goto tx_out;
    }

    codec_id_t in_codec = s->in_codec;
    {
        static unsigned enter_dbg = 0;
        if (enter_dbg++ % 50 == 0) {
            llog(LOG_INFO, "ai",
                 "TX enter len=%zu format=%d in_codec=%d pt_in=%d tx_tc=%p",
                 len, format, (int)in_codec, (int)s->pt_in, (void *)s->tx_tc);
        }
    }
    uint8_t   pt       = 8;  /* 默认 PCMA */
    if (in_codec != CODEC_PCMA && in_codec != CODEC_NONE) {
        const codec_ops_t *cops = codec_registry_find(in_codec);
        if (cops && cops->default_pt >= 0) pt = (uint8_t)cops->default_pt;
    }
    uint32_t  ssrc     = s->ssrc;
    uint16_t *seq_ptr  = &s->seq;
    uint32_t *ts_ptr   = &s->ts;
    int       tx_leg   = s->tx_leg;   /* 1=呼入/桥接；0=单腿 originate */
    pthread_mutex_unlock(&s->lock);

    /* format=1 (PCM16 raw) -> one-shot encode to in_codec, no intermediate PCMA loss
     * format=0（PCMA）→ 走 transcode PCMA→in_codec（旧路径，兼容） */
    const uint8_t *tx_data = data;
    size_t tx_len = len;
    uint8_t tc_buf[2048];

    if (format == 1) {
        /* --- format=1：PCM16 raw → in_codec（一次 encode）---
         * Go agent NWAYTTS 合成的是 8kHz 16bit mono PCM16_LE，
         * 我们跳过 Go 侧 PCM16→PCMA（8bit 有损编码），直接在 C 侧
         * 用 G.711 encoder.encode() 一次编码到 in_codec。
         * 对比原来两次编码（Go PCM16→PCMA + C PCMA→in_codec），
         * 现在只编码 1 次 = 和用户说话链路同保真度。 */
        /* 编码器 ops 与句柄逐帧在 s->lock 内按当前 in_codec 配对解析 */

        /* 懒创建 encoder sess（欢迎语阶段 in_codec 可能还是默认 CODEC_PCMA）*/
        /* 在 s->lock 内懒创建/取用：会话退出清理也在 s->lock 内释放 tx_pcm16_enc，杜绝 UAF */
        const codec_ops_t *enc_ops = NULL;
        pthread_mutex_lock(&s->lock);
        if (!s->tx_pcm16_enc) {
            codec_sess_t *enc = NULL;
            const codec_ops_t *init_ops = codec_registry_find(s->in_codec != CODEC_NONE ? s->in_codec : CODEC_PCMA);
            int erc0 = (init_ops && init_ops->encoder_init) ? init_ops->encoder_init(NULL, &enc)
                     : (init_ops && init_ops->init ? init_ops->init(NULL, &enc) : NSBC_ERR);
            if (erc0 == NSBC_OK && enc) s->tx_enc_ops = init_ops;
            else enc = NULL;
            /* 赋值回 session（下次就懒不到了）*/
            s->tx_pcm16_enc = enc;
        }
        enc_ops = s->tx_enc_ops;
        pthread_mutex_unlock(&s->lock);
        if (!enc_ops) {
            ai_session_unref(s);
            return NSBC_NOENT;
        }

        /* dynamic sample rate from codec_ops->clock_rate instead of hardcoded 8000
         * 硬编码 8kHz 会导致 G.722(16k) 等非 8k codec 半速快放 */
        int codec_rate = enc_ops->clock_rate > 0 ? enc_ops->clock_rate : 8000;
        int input_rate = 8000;  /* Go TTS 喂的固定 8kHz PCM16（format=1 约定）*/

        /* P3 defense: resample gap when codec_rate != 8000
         * 当前 resample.c 只有骨架（resampler_process 返回 NOTSUP），
         * 所以非 8kHz codec 的 TX 路径暂时不通 —— 打 WARN 提醒运维
         * （RX 侧 codec_registry_find_pt 已修复 clock_rate 过滤，
         * 16kHz static PT codec 会被 drop；动态 PT 需要 SDP rtpmap）*/
        if (codec_rate != input_rate) {
            static __thread int rate_mismatch_warned = 0;
            if (!rate_mismatch_warned++) {
                llog(LOG_WARN, "ai",
                    "⚠️ TX path: input PCM16 rate=%d ≠ codec rate=%d (codec=%s) → "
                    "resample skeleton NOTSUP, encode 可能歪音",
                    input_rate, codec_rate, enc_ops->name);
            }
        }

        /* 按 codec ptime_ms + 真实 clock_rate 动态算帧长
         * G.711 ptime=20ms, 8kHz → 160 samples → ts_inc=160
         * G.722 ptime=20ms, 16kHz → 320 samples → ts_inc=320 */
        int ptime_ms = enc_ops->ptime_ms > 0 ? enc_ops->ptime_ms : 20;
        size_t samples_per_frame = (size_t)ptime_ms * (size_t)codec_rate / 1000;
        size_t bytes_per_frame   = samples_per_frame * 2; /* 16bit → bytes */
        uint32_t ts_inc = (uint32_t)ptime_ms * (uint32_t)codec_rate / 1000;

        /* ★ TX 噪声根因修复：尾帧 zero-padding
         *
         * Go sendAudioPaced 每包 640B (40ms)，C 按 320B (20ms) 分帧。
         * 最后一包如果不是整倍数（如 TTS 总长度 6410B → 最后一包 10B），
         * 原来直接 encode 非整帧 → bridge_send_raw 仍然 ts+=160（按整帧）
         * → RTP timestamp 跳跃 → 接收端解码器 concealment/interpolate → 噼啪噪声！
         *
         * 修复：所有帧都 zero-pad 到 bytes_per_frame，确保 encode 输入和
         * ts_inc 严格对齐。尾帧静音 padding 不影响音质（G.711 每 sample 独立编码）。
         *
         * 注：曾考虑 silence gate（跳过 near-zero 帧），但跳过帧会让 ts 不推进，
         * 连续跳过 N 帧后 ts 跳跃 N*ts_inc → 同样产生解码噪声 → 放弃。
         * G.711 编码静音成本极低（每帧 160B），不值得冒 timestamp gap 的风险。 */
        int16_t pcm_frame_buf[1024];  /* 栈上局部缓冲（最多 1024 samples ≈ 64ms @8k）*/

        for (size_t off = 0; off < len; ) {
            const codec_ops_t *enc_ops = NULL;
            uint16_t lseq = 0;
            uint32_t lts = 0;
            /* 锁内按当前 s->in_codec 解析 ops/句柄与帧长；若 re-INVITE 换 codec 先释放旧会话再建新会话 */
            pthread_mutex_lock(&s->lock);
            codec_id_t cur_c = s->in_codec != CODEC_NONE ? s->in_codec : CODEC_PCMA;
            enc_ops = codec_registry_find(cur_c);
            if (!enc_ops || !enc_ops->encode || (!enc_ops->encoder_init && !enc_ops->init)) {
                pthread_mutex_unlock(&s->lock);
                ret = NSBC_NOENT;
                goto tx_out;
            }
            if (s->tx_pcm16_enc && s->tx_enc_ops != enc_ops) {
                if (s->tx_enc_ops && s->tx_enc_ops->fini)
                    s->tx_enc_ops->fini(s->tx_pcm16_enc);
                s->tx_pcm16_enc = NULL;
                s->tx_enc_ops = NULL;
            }
            if (!s->tx_pcm16_enc) {
                codec_sess_t *enc = NULL;
                int erc = enc_ops->encoder_init ? enc_ops->encoder_init(NULL, &enc)
                                                : enc_ops->init(NULL, &enc);
                if (erc == NSBC_OK && enc) { s->tx_pcm16_enc = enc; s->tx_enc_ops = enc_ops; }
                else {
                    if (enc && enc_ops->fini) enc_ops->fini(enc);
                    pthread_mutex_unlock(&s->lock);
                    ret = NSBC_NOENT;
                    goto tx_out;
                }
            }
            codec_rate = enc_ops->clock_rate > 0 ? enc_ops->clock_rate : 8000;
            ptime_ms = enc_ops->ptime_ms > 0 ? enc_ops->ptime_ms : 20;
            samples_per_frame = (size_t)ptime_ms * (size_t)codec_rate / 1000;
            bytes_per_frame = samples_per_frame * 2;
            ts_inc = (uint32_t)ptime_ms * (uint32_t)codec_rate / 1000;
            if (bytes_per_frame == 0 || bytes_per_frame > sizeof(pcm_frame_buf) ||
                samples_per_frame == 0) {
                pthread_mutex_unlock(&s->lock);
                ret = NSBC_INVAL;
                goto tx_out;
            }
            pt = enc_ops->default_pt >= 0 ? (uint8_t)enc_ops->default_pt : (cur_c == CODEC_PCMU ? 0 : 8);
            size_t remaining = len - off;
            size_t frame_bytes = (remaining > bytes_per_frame) ? bytes_per_frame : remaining;

            /* 拷贝到局部缓冲 + zero-pad 剩余字节 */
            memcpy(pcm_frame_buf, data + off, frame_bytes);
            if (frame_bytes < bytes_per_frame) {
                memset((uint8_t *)pcm_frame_buf + frame_bytes, 0,
                       bytes_per_frame - frame_bytes);
            }

            /* AECM 远端参考：我们发给话机的 TTS 就是回声来源。
             * 只支持窄带 8kHz。★ 必须喂「客户腿」的 AECM 实例：
             * near 侧处理的是 s->dsp[cust_leg]，而 cust_leg = 1 - tx_leg。
             * 原实现写死 dsp[0]：呼入(tx_leg=1→cust_leg=0) 恰好正确，
             * 但单腿外呼(tx_leg=0→cust_leg=1) 时 far 进了 dsp[0]、near 走 dsp[1]，
             * 后者 far_ever 永远为 0 → AECM 根本不启用 → 外呼免提回音全进 ASR。 */
            /* 持 s->lock 保护 dsp 与编码器（会话退出清理在 s->lock 内释放它们） */

            if (codec_rate == 8000) {
                int far_leg = s->cust_leg_fixed
                    ? s->cust_leg
                    : (1 - __atomic_load_n(&s->tx_leg, __ATOMIC_RELAXED));
                if (far_leg < 0 || far_leg > 1) far_leg = 0;
                ai_dsp_far(&s->dsp[far_leg], pcm_frame_buf, samples_per_frame);
            }

            media_frame_t mf = {
                .pcm      = pcm_frame_buf,
                .samples  = samples_per_frame,   /* 始终整帧 → ts_inc 严格对齐 */
                .rate     = codec_rate,
                .channels = 1,
            };
            size_t out_len = 0;
            int rc = enc_ops->encode(s->tx_pcm16_enc, &mf, tc_buf, sizeof(tc_buf), &out_len);
            codec_sess_t *enc = s->tx_pcm16_enc;
            lseq = s->seq;
            lts = s->ts;
            s->seq = (uint16_t)(s->seq + 1);
            s->ts += ts_inc;
            pthread_mutex_unlock(&s->lock);
            off += bytes_per_frame;   /* 失败分支 continue 前推进 off，防死循环 */
            if (rc != NSBC_OK || out_len == 0) {
                /* 诊断：encode 失败原来静默 continue，导致整段音频零包发出但仍返回 OK。
                 * 真实话机 PCMA(pt=8) 场景实测走到这里。 */
                static int enc_dbg = 0;
                if (enc_dbg < 6) {
                    llog(LOG_WARN, "ai",
                         "TX encode SKIP rc=%d out_len=%zu codec=%s enc=%p "
                         "samples=%zu frame_bytes=%zu codec_rate=%d in_codec=%d pt=%u",
                         rc, out_len, enc_ops->name, (void *)enc,
                         (size_t)samples_per_frame, bytes_per_frame, codec_rate,
                         (int)in_codec, pt);
                    enc_dbg++;
                }
                continue;
            }

            /* tx_leg → bridge_send_raw 内部 dst_side = 1-tx_leg。
             * 呼入/桥接（tx_leg=1）→ dst_side=0 发回主叫；
             * 单腿 originate（tx_leg=0）→ dst_side=1 发往被叫。
             * 单腿本地媒体（local_media）时 bridge_send_raw 会强制 dst_side=0，
             * 因此呼入场景 leg 取 0 或 1 结果相同，此改动无副作用。 */
            int n = bridge_send_raw(g_ai.bridge, call_key, tx_leg,
                                    tc_buf, out_len, pt, ssrc, &lseq, &lts, ts_inc);
            /* 诊断：原来 n<0 且非 -ENODEV 时静默忽略，导致"命令返回 OK 但没有 RTP 发出"。
             * 重启后前 6 帧打 INFO（含 rc），之后只在失败时打 WARN。 */
            {
                static unsigned ai_tx_dbg = 0;
                if (n < 0) {
                    llog(LOG_WARN, "ai",
                         "TX bridge_send_raw FAIL rc=%d leg=%d codec=%s out_len=%zu pt=%u ts_inc=%u",
                         n, tx_leg, enc_ops->name, out_len, pt, ts_inc);
                } else if (ai_tx_dbg++ % 50 == 0) {
                    llog(LOG_INFO, "ai",
                         "TX#%u ok rc=%d leg=%d codec=%s out_len=%zu pt=%u ssrc=%u seq=%u ts=%u ts_inc=%u",
                         ai_tx_dbg, n, tx_leg, enc_ops->name, out_len, pt, ssrc, lseq, lts, ts_inc);
                }
            }
            if (n < 0 && n == -ENODEV) { ret = NSBC_AGAIN; goto tx_out; }
        }
        ret = NSBC_OK;
        goto tx_out;
    }

    /* --- format=0：PCMA → in_codec（transcode 一次或直通）---
     * 内部统一 PCMA，如果 in_codec == PCMA 则不转码直接注入 */
    /* format=0 的 data 是 PCMA 字节流：AECM farend 需要 PCM16，先解一份喂 far。
     * ★ far 必须进「客户腿」的 AECM 实例（与 near 侧 s->dsp[cust_leg] 对应，
     * cust_leg = 1 - tx_leg），不能写死 leg 0 —— 见 format=1 分支同处注释。 */
    {
        int16_t far_pcm[1024];
        size_t  far_n = (len < sizeof(far_pcm) / 2) ? len : sizeof(far_pcm) / 2;
        size_t  got = g711_alaw_decode(data, far_n, far_pcm);
        if (got > 0) {
            pthread_mutex_lock(&s->lock);
            int far_leg = s->cust_leg_fixed
                ? s->cust_leg
                : (1 - __atomic_load_n(&s->tx_leg, __ATOMIC_RELAXED));
            if (far_leg < 0 || far_leg > 1) far_leg = 0;
            ai_dsp_far(&s->dsp[far_leg], far_pcm, got);
            pthread_mutex_unlock(&s->lock);
        }
    }

    /* 持 s->lock 使用 s->tx_tc：会话线程退出清理也在 s->lock 内关闭 tx_tc，防并发释放 UAF */
    pthread_mutex_lock(&s->lock);
    if (s->tx_tc) {
        size_t out_len = 0;
        int rc = transcode_process(s->tx_tc, data, len, tc_buf, sizeof(tc_buf), &out_len);
        pthread_mutex_unlock(&s->lock);
        if (rc != NSBC_OK) {
            ret = (rc == NSBC_AGAIN) ? NSBC_OK : NSBC_NOENT;
            goto tx_out;
        }
        if (out_len == 0) { ret = NSBC_OK; goto tx_out; }
        tx_data = tc_buf;
        tx_len = out_len;
    } else {
        pthread_mutex_unlock(&s->lock);
    }

    /* bridge_send_raw 签名：
     *   int bridge_send_raw(bridge_mgr_t *m, void *call_key, int leg,
     *                       const void *payload, size_t len, uint8_t pt,
     *                       uint32_t ssrc, uint16_t *seq, uint32_t *ts, uint32_t ts_inc);
     * 返回实际 send 字节数（含 RTP 头），<0 表示失败 */
    int n = bridge_send_raw(g_ai.bridge, call_key, tx_leg,
                            tx_data, tx_len, pt, ssrc, seq_ptr, ts_ptr, 160);
    {
        static int f0_dbg = 0;
        if (f0_dbg < 6) {
            llog(LOG_INFO, "ai", "TX fmt0 send rc=%d len=%zu pt=%u", n, tx_len, pt);
            f0_dbg++;
        }
    }
    if (n < 0) {
        ret = (n == -ENODEV) ? NSBC_AGAIN : NSBC_NOENT;
        goto tx_out;
    }
    ret = NSBC_OK;

tx_out:
    /* 所有跳到这里的路径均已释放 s->lock，只有此处统一归还函数持有的 s 引用 */
    ai_session_unref(s);
    return ret;
}

/* ================================================================== */
/* per-call 处理线程 stub（pthread_create 只收一个 (void*)）              */
/* ================================================================== */

static void *ai_session_thread_stub(void *arg)
{
    ai_session_t *s = (ai_session_t *)arg;
    ai_store_t *st = &g_ai;
    llog(LOG_INFO, "ai", "thread start call=%p", s->call_key);

    /* running / closing 全部走 __atomic 访问，消除跨线程非原子读写 UB */
    while (__atomic_load_n(&s->running, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        /* ★ 会话持有 call_ref，但若呼叫已销毁（magic==0）则自终止：
         * 覆盖「call_destroy 早于 session 入表、end hook 未查到 s」的极端竞态窗口。 */
        if (!s->call_ref || !b2b_call_is_alive(s->call_ref)) {
            __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
            break;
        }
        /* transfer 触发（移到最前，producer 与任何模式都能触发，修复原 bug）
         * 锁只用来摘 transfer_dest/pending，之后必须已经释放（原实现在
         * 分支内 unlock 后又在循环尾 unlock 一次 → 重复解锁 UB）。 */
        char dest[256];
        int has_xfer = 0;
        dest[0] = '\0';
        pthread_mutex_lock(&s->lock);
        if (s->transfer_pending && s->transfer_dest[0]) {
            snprintf(dest, sizeof(dest), "%s", s->transfer_dest);
            s->transfer_pending = 0;
            has_xfer = 1;
        }
        pthread_mutex_unlock(&s->lock);

        if (has_xfer) {
            llog(LOG_INFO, "ai", "ai_session transfer trigger call=%p dest=%s",
                 s->call_key, dest);
            /* ★ 单腿 local:ai 呼叫没有 B 腿：b2b_transfer_call 的 REFER 状态机
             * 按"A 被 BYE 后 B↔C 继续"建模（b2b__xfer_invite_c 取 leg[ua^1] 当
             * 保活腿），单腿场景下那条腿不存在 → 会把主叫直接 BYE 掉，坐席
             * 应答后也没有对端媒体（1001 一听无声立刻挂机）。
             * 改走服务端补 B 腿（与 IVR 转接同一能力）：INVITE 坐席 → 应答后
             * offer/answer hook 复用 A 腿已通告的 relay 端口，A↔B 双向桥接。 */
            /* ★ UAF/错转防护：只用会话持有的 s->call_ref（保证 slab 内存不被回收复用），
             * 转接前必须过 b2b_call_is_alive + call_lock 内 !dead 双重检查，绝不把已销毁
             * 呼叫转走或错转给 slab 复用后的其他电话。 */
            b2b_call_t *xc = s->call_ref;
            if (!xc || !b2b_call_is_alive(xc)) {
                llog(LOG_WARN, "ai", "call not alive before xfer, stop AI thread call=%p",
                     s->call_key);
                __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
                break;
            }
            int single_leg = 0;
            int call_dead = 0;
            call_lock(xc);
            call_dead = xc->dead;
            single_leg = (xc->local_media != 0);
            call_unlock(xc);
            if (call_dead || !b2b_call_is_alive(xc)) {
                llog(LOG_WARN, "ai", "call dead before xfer, stop AI thread call=%p",
                     s->call_key);
                __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
                break;
            }
            int trc;
            if (single_leg) {
                /* 标记：坐席（B 腿）挂机时不拆呼叫，交还 AI 继续服务 */
                b2b_mark_ai_human_xfer(xc, 1);
                trc = b2b_transfer_attach_b(xc, dest, 1);
                if (trc != NSBC_OK) b2b_mark_ai_human_xfer(xc, 0);
                llog(trc == NSBC_OK ? LOG_INFO : LOG_WARN, "ai",
                     "ai_session transfer(attach_b) rc=%d call=%p dest=%s",
                     trc, s->call_key, dest);
            } else {
                trc = b2b_transfer_call(xc, -1, dest,
                                        CCF_XFER_BLIND, NULL, NULL);
                llog(trc == NSBC_OK ? LOG_INFO : LOG_WARN, "ai",
                     "ai_session transfer(refer) rc=%d call=%p dest=%s",
                     trc, s->call_key, dest);
            }

            if (trc == NSBC_OK && single_leg) {
                /* 单腿：会话不销毁，只挂起（人物直通期间 AI 不抓音/不播出）。
                 * 坐席挂机后 b2bua 会调 ai_set_producer(call,1) 解除挂起，
                 * 同一通呼叫继续人机对话，多轮上下文保留。 */
                pthread_mutex_lock(&s->lock);
                s->suspended = 1;
                s->r_tail = s->r_head;   /* 丢掉转人工前残留音频 */
                pthread_mutex_unlock(&s->lock);
                ai_set_producer(s->call_key, 0);   /* 停 VAD，坐席通话期间 AI 不参与 */
                llog(LOG_INFO, "ai",
                     "ai_session 挂起（转人工座席通话中）call=%p — 座席挂机后自动恢复",
                     s->call_key);
            } else if (trc == NSBC_OK) {
                __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
                break;
            } else {
                /* 失败（目标未注册 404 / 目标拒绝）不能结束会话：
                 * 主叫会听到长时间静音，表现为"回了一句就没有下文"。 */
                llog(LOG_WARN, "ai",
                     "ai_session transfer 未完成，保留 AI 会话继续服务 call=%p",
                     s->call_key);
            }
        }
        nanosleep((const struct timespec[]){{0, 20 * 1000 * 1000}}, NULL);
    }

    __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);

    /* 线程退出清理（★ 顺序调整：先 unlink 从 store 摘除再清理资源，外部立即查不到本 s；
     * 线程仍持有自身生命周期 1 份引用，unlink 只释放链表那份引用，此后 s 结构体仍存活） */
    pthread_mutex_lock(&st->lock);
    pthread_mutex_lock(&s->lock);
    ai_store_unlink_locked(st, s);
    s->producer = 0;
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_unlock(&st->lock);

    /* ★ transfer 或其他原因退出线程前，必须先停 producer → 停 VAD 引擎 + 通知 ai_agent。
     * VAD 按 call_key 硬启停（无引用计数），上面已从 store unlink；
     * 经 ai_vad_stop_guarded 在 g_vad_ops_lock 内复查 store 无新会话后才调底层 stop，
     * 避免误杀同 call_key 新会话刚建好的 VAD 实例。 */
    llog(LOG_INFO, "ai", "thread exit cleanup call=%p (producer→0, vad_stop)", s->call_key);
    ai_vad_stop_guarded(s, 1);

    /* 转码/编码/DSP 资源在 s->lock 内释放（与持 s->lock 的媒体收发互斥），全生命周期只释放这一次 */
    ai_session_free_media_res(s);

    /* call_ref 在所有对呼叫内容的使用结束之后再释放（防止过早释放 slab 后被复用）；
     * 释放后只按 %p 打印指针值，绝不再解引用呼叫结构体字段。 */
    if (s->call_ref) {
        b2b_call_put(s->call_ref);
        s->call_ref = NULL;
    }

    llog(LOG_INFO, "ai", "thread exit call=%p", s->call_key);
    /* ★ 原代码此处直接 pthread_mutex_destroy(&s->lock); free(s); 会与外部清理/reaper 双重释放，
     * 且 joinable 线程自行退出无人 join 会泄漏 pthread 控制块（zombie thread）。
     * 现改为自我投递专职 reaper（reaper 负责唯一一次 pthread_join 并归还 reaper 引用），
     * 随后归还线程生命周期引用；此后 s 可能已被释放（fini shutdown 路径），绝不再触碰 s。 */
    ai_session_schedule_reap(s);
    ai_session_unref(s);
    __atomic_sub_fetch(&g_live_threads, 1, __ATOMIC_ACQ_REL);
    return NULL;
}

/* P0-1: b2b_call_destroy 回调 —— 主动关 per-call session 线程
 * 在 call_destroy 末尾（mem_obj_release 之前）调，must return quickly (no blocking).
 * 这里只做 running=0 + 异步 pthread_join（timeout 1s，超时 log 但不阻塞 call_destroy）。
 * 线程退出时会从链表摘除 session 并 free。*/
static void ai_on_call_destroy_body(void *call_key, int a_final, void *ud)
{
    ai_store_t *st = (ai_store_t *)ud;
    if (!st || !call_key || __atomic_load_n(&st->unloading, __ATOMIC_ACQUIRE)) return;

    /* ★ P1-14 reactor 零阻塞与防 UAF 设计：
     * 1) 持 st->lock 期间 victim 必挂在链表中（持链表引用），绝不可能被线程/reaper free；
     * 2) 在 st->lock 内直接原子置 closing=1、running=0，立即解锁，此后绝不再解引用 victim
     *    （下方 if (!victim) 只比较局部指针变量值是否为 NULL，不读 victim 指向的内存）；
     * 3) 不做 pthread_join / pthread_timedjoin_np / usleep：原实现最长 10s 阻塞会把 SIP
     *    reactor 卡死。会话线程 20ms tick 醒来自然退出、自我 unlink、释放资源并投 reaper。 */
    ai_session_t *victim = NULL;
    pthread_mutex_lock(&st->lock);
    victim = ai_store_find_locked(st, call_key);
    if (victim) {
        __atomic_store_n(&victim->closing, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&victim->running, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&st->lock);

    if (!victim) return;
    llog(LOG_INFO, "ai", "call_destroy call=%p a_final=%d → stop session",
         call_key, a_final);

    /* emit AI_SESSION_CLOSED via uds_send_session (same 'session' topic path as OPENED) */
    if (b2b_call_is_alive(call_key)) {
        b2b_call_t *b2b = (b2b_call_t *)call_key;
        /* 同 AI_SESSION_OPENED：单腿 originate 只有 leg[1] 有 callid */
        const char *cid = (b2b->leg[0].callid[0]) ? b2b->leg[0].callid
                        : (b2b->leg[1].callid[0]) ? b2b->leg[1].callid
                        : "unknown";
        char sess[256];
        snprintf(sess, sizeof(sess),
            "{\"event\":\"ai_session_closed\",\"call_id\":\"%s\",\"a_final\":%d}",
            cid, a_final);
        uds_send_session(sess);
    }

    /* 原阻塞等待代码已废弃（保留原注释说明历史背景）：
     * 最多等 10s pthread_join —— transfer 触发 + 线程清理可能耗时，
     * 加长到 10s 避免 call_destroy 还没等完 AI 请求就释放 call 对象。
     *  pthread_timedjoin_np 的 timespec 是**绝对时间**（CLOCK_REALTIME），
     * old code wrote {10,0} = year 1970, immediate timeout -> call_destroy releases call early
     * 对象，空转线程随后解引用已释放内存（延时崩溃/段错误）。
     * 线程自己会 free session —— 如果 join 成功线程退出时已经 free 了；
     * 如果 timeout，我们在这里兜底 free（但要先从链表摘——可能线程也在 free，
     * 简单起见 timeout 时不 free，让进程退出时 fini 统一清）
     * —— 现由 s->call_ref 持引用保护 slab 不被复用 + 专职 reaper 后台 join 取代，本函数微秒级返回。 */
}

static void ai_on_call_destroy(void *call_key, int a_final, void *ud)
{
    __atomic_add_fetch(&g_end_inflight, 1, __ATOMIC_SEQ_CST);
    if (!__atomic_load_n(&g_ai.unloading, __ATOMIC_ACQUIRE))
        ai_on_call_destroy_body(call_key, a_final, ud);
    __atomic_sub_fetch(&g_end_inflight, 1, __ATOMIC_SEQ_CST);
}

/* ================================================================== */
/* public API — request AI session blind transfer to agent           */
/* ================================================================== */

/* 从 A 腿请求 URI / To 头提取 SIP domain（租户 realm）。
 * 入站 INVITE 的 leg[0].ruri 形如 "sip:1001@acme.com" / "sip:1001@acme.com:5080"。
 * 顺序：先 ruri 后 to；都取不到回退 "nsbc.local"（保持旧行为可跑通）。
 * 为什么不用 core->cfg.realm：b2b_core_t 在 b2bua.h 中是不透明类型，
 * ai_dialog 拿不到 cfg；从呼叫本身提取还能天然跟随多租户。 */
static void ai_realm_of_call(b2b_call_t *b2b, char *out, size_t outsz)
{
    out[0] = '\0';
    if (!b2b || outsz == 0) return;
    const char *cands[2] = { b2b->leg[0].ruri, b2b->leg[0].to };
    for (int i = 0; i < 2 && !out[0]; ++i) {
        const char *s = cands[i];
        if (!s || !s[0]) continue;
        const char *at = strchr(s, '@');
        if (!at) continue;
        at++;
        size_t n = 0;
        while (at[n] && at[n] != ';' && at[n] != '>' && at[n] != '?' &&
               at[n] != ' ' && at[n] != '\r' && at[n] != '\n' &&
               n + 1 < outsz)
            n++;
        if (n > 0) {
            memcpy(out, at, n);
            out[n] = '\0';
        }
    }
    if (!out[0]) snprintf(out, outsz, "%s", "nsbc.local");
}

/* AI 转队列选员：只接受“当前有注册绑定的内部分机”。
 * 外部分机靠 trunk 外呼，无法用 sip:<ext>@<realm> 表达，直接排除；
 * 没有可用成员时由调用方返回失败，避免 REFER 到永远接不通的分机。 */
typedef struct {
    struct nsbc_ctx *ctx;
    const char    *realm;
} ai_qavail_t;

static int ai_queue_member_avail(const char *ext, void *ud)
{
    ai_qavail_t *av = (ai_qavail_t *)ud;
    const ep_ext_t *ep;
    char aor[256];
    loc_binding_t b;
    if (!av || !av->ctx || !ext || !ext[0]) return 0;
    ep = ep_lookup(ext, av->realm);
    if (!ep) return 0;
    if (strcmp(ep->ext_type, "external") == 0) return 0;
    snprintf(aor, sizeof(aor), "%s@%s", ext, av->realm);
    return av->ctx->loc_db
        ? (loc_query((loc_db_t *)av->ctx->loc_db, aor, &b, 1, nsbc_now_ms()) > 0)
        : 0;
}

/* 外部（OAM CLI / LLM function call / Webhook / IVR）可调用此 API
 * 让 AI session 在下次 ASR→LLM→TTS 管道跑完后（或立即如果管道空闲）
 * 调 b2b_transfer_call(call, -1, dest, CCF_XFER_BLIND) 发 REFER。
 *
 * 非阻塞：只设 session->transfer_dest + transfer_pending=1，
 * 实际 transfer 由 ai_session_thread 自己做（避免跨线程碰 b2b_call_t）。
 *
 * 返回：NSBC_OK=设置成功；NSBC_NOENT=call_key 没 session；NSBC_INVAL=dest 非法 */
int ai_request_transfer(void *call_key, const char *dest)
{
    if (!call_key || !dest || !dest[0]) return NSBC_INVAL;
    size_t dl = strlen(dest);
    if (dl > 256) return NSBC_INVAL;
    for (size_t i = 0; i < dl; ++i) {
        unsigned char ch = (unsigned char)dest[i];
        if (ch < 0x21 || ch > 0x7e) return NSBC_INVAL; /* 白名单校验 */
    }

    /* 不支持的 target 前缀：b2b_transfer_call 只会向对端发 REFER，语义是
     * “让对端去拨这个 URI”。对端拨不了 ACD 队列，也无法从 URI 表达
     * “走哪条中继”。这些目标需要 C 核心内部改呼叫目标 + 重建 B 腿
     * （Phase 3 b2b_retarget_call），当前明确拒绝，避免拼出
     * sip:queue:sales@realm 这种坏 URI 静默下沉。
     * 例外：queue:<name> 由本函数先按队列策略选出一个可振铃成员分机，
     * 再转成 sip:<member>@<realm>（直接转给该座席，非排队等待）。 */
    if (!strncmp(dest, "trunk:", 6) ||
        !strncmp(dest, "gateway:", 8) || !strncmp(dest, "route:", 6) ||
        !strncmp(dest, "ivr:", 4)     || !strcmp(dest, "hangup")) {
        llog(LOG_WARN, "ai",
             "ai_request_transfer: dest='%s' 需要内部改目标能力（未实现），拒绝", dest);
        return NSBC_PERM_DENIED;
    }

    pthread_mutex_lock(&g_ai.lock);
    ai_session_t *s = ai_store_find_locked(&g_ai, call_key);
    if (!s) {
        pthread_mutex_unlock(&g_ai.lock);
        llog(LOG_WARN, "ai", "ai_request_transfer: no session for call=%p", call_key);
        return NSBC_NOENT;
    }

    /* dest 归一化：
     *   - 含 "sip:"/"sips:" 前缀或 "@" → 已是完整 SIP URI，原样使用
     *   - "extension:<num>" → 剥前缀后按分机号补全本呼叫 realm
     *   - 其它（纯分机号）→ 按分机号补全本呼叫 realm
     * realm 从 A 腿 ruri/to 提取，不再写死 nsbc.local（多租户下会拨错域）。 */
    char full_dest[300];
    if (!strncmp(dest, "queue:", 6)) {
        /* queue:<name>：按队列策略选一个当前可振铃的内部分机，再转给它。
         * 这是“转到队列的可用座席”，不是排队等待的完整 ACD；没有可用
         * 成员时明确失败，避免 REFER 到一个永远接不通的目标。 */
        const char *qname = dest + 6;
        cc_mgr_t *mgr = (g_ai.ctx && g_ai.ctx->cq_mgr)
                        ? (cc_mgr_t *)g_ai.ctx->cq_mgr : NULL;
        char realm[128];
        char member[AGENT_EXT_MAX];
        ai_qavail_t av;
        int prc;
        if (!qname[0] || mgr == NULL) {
            pthread_mutex_unlock(&g_ai.lock);
            return NSBC_NOENT;
        }
        ai_realm_of_call((b2b_call_t *)call_key, realm, sizeof(realm));
        av.ctx = g_ai.ctx;
        av.realm = realm;
        prc = cq_pick_member(mgr, realm, qname, 0,
                             ai_queue_member_avail, &av, call_key,
                             member, sizeof(member));
        if (prc != 0) {
            pthread_mutex_unlock(&g_ai.lock);
            llog(LOG_WARN, "ai", "transfer queue '%s': no available agent (rc=%d)",
                 qname, prc);
            return NSBC_NOENT;
        }
        snprintf(full_dest, sizeof(full_dest), "sip:%s@%s", member, realm);
        llog(LOG_INFO, "ai", "transfer queue '%s' → agent '%s'@'%s'",
             qname, member, realm);
    } else if (strstr(dest, "sip:") || strchr(dest, '@')) {
        snprintf(full_dest, sizeof(full_dest), "%s", dest);
    } else {
        const char *user = (!strncmp(dest, "extension:", 10)) ? dest + 10 : dest;
        if (!user[0]) {
            pthread_mutex_unlock(&g_ai.lock);
            return NSBC_INVAL;
        }
        char realm[128];
        ai_realm_of_call((b2b_call_t *)call_key, realm, sizeof(realm));
        snprintf(full_dest, sizeof(full_dest), "sip:%s@%s", user, realm);
    }
    /* b2b_transfer_call 对 refer_to 有 256 字节上限，超长在此提前拒绝，
     * 避免设置成功后在 session 线程里才失败、调用方却收到 OK。 */
    if (strlen(full_dest) > 256) {
        pthread_mutex_unlock(&g_ai.lock);
        return NSBC_INVAL;
    }

    pthread_mutex_lock(&s->lock);
    snprintf(s->transfer_dest, sizeof(s->transfer_dest), "%s", full_dest);
    s->transfer_pending = 1;
    pthread_mutex_unlock(&s->lock);
    pthread_mutex_unlock(&g_ai.lock);
    llog(LOG_INFO, "ai", "ai_request_transfer call=%p dest=%s → %s (pending)",
         call_key, dest, full_dest);
    return NSBC_OK;
}

/* ================================================================== */
/* ai_dp_backend_name — 从拨号规则解析 ai_backends.name
 *
 * 优先级：app_chain data（{"app":"ai","data":"sales_bot"}）> target 后缀
 * （target="local:ai:sales_bot"）。只放行 [A-Za-z0-9._-]，其余字符丢弃，
 * 避免任意字符串被拼进 AI_SESSION_OPENED 的 JSON；结果为空 = 用 agent 默认后端。
 */
static void ai_dp_backend_name(const char *data, const char *target,
                               char *out, size_t outsz)
{
    if (!out || outsz == 0) return;
    out[0] = '\0';

    const char *src = NULL;
    if (data && data[0]) {
        src = data;
    } else if (target) {
        static const char pfx[] = "local:ai:";
        if (strncmp(target, pfx, sizeof(pfx) - 1) == 0 && target[sizeof(pfx) - 1])
            src = target + sizeof(pfx) - 1;
    }
    if (!src) return;

    size_t o = 0;
    for (const char *p = src; *p && o + 1 < outsz; p++) {
        char ch = *p;
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.')
            out[o++] = ch;
    }
    out[o] = '\0';
}

/* P0-2: dp app "ai" 执行 —— 在 INVITE resolve 命中 dialplan ai app_chain 时调
 * 创建 per-call ai_session（早于 ai_rec_feed 全局 hook 创建的时间点）。
 * 立即返回 APP_RC_OK（per-call 线程异步处理媒体桥接：抓流/转码/注入/转人工，
 * 不阻塞 dialplan 执行器）。session 由 dp "ai" app 创建即启用。*/
static app_rc_t ai_app_exec(app_ctx_t *c, const char *data, void *ud)
{
    ai_store_t *st = (ai_store_t *)ud;
    if (!st || __atomic_load_n(&st->unloading, __ATOMIC_ACQUIRE) ||
        !st->cfg.enabled || !c || !c->call_key)
        return APP_RC_FAILED;

    /* 页面「AI Backends」里的后端名：app data > target 后缀 local:ai:<name> */
    char backend[64];
    ai_dp_backend_name(data, c->dp_target, backend, sizeof(backend));

    /* 统一走 ai_session_find_or_create（内部持 st->lock 查找）：健康会话直接复用，
     * 正在关闭的旧实例会被摘除并新建，避免原逻辑查到 closing 旧实例而漏建新会话。 */
    {
        /* ★ 修复 payload 误判：pt_in 不能硬编码 0（PCMU）。
         * 从 A 腿 SDP offer 解析真实 codec PT（microsip 配 PCMA 时 = 8），
         * AI_SESSION_OPENED 事件带正确的 pt_in/in_codec，Go agent 才能正确编码 TX 音频。 */
        int real_pt = ai_first_audio_pt((b2b_call_t *)c->call_key);
        llog(LOG_INFO, "ai", "ai_app_exec: A-leg offer first audio pt=%d backend='%s'",
             real_pt, backend);
        ai_session_t *s = ai_session_find_or_create(st, c->call_key, real_pt, "dp_ai", backend,
                                      c->dp_profile ? c->dp_profile : "");
        if (!s) {
            llog(LOG_WARN, "ai", "ai_app_exec: session create failed");
            return APP_RC_FAILED;
        }
    }

    llog(LOG_INFO, "ai", "dp ai app fired call=%p target=%s backend='%s'",
         c->call_key, c->dp_target ? c->dp_target : "", backend);
    return APP_RC_OK;
}

/* 外呼转 AI（originate 尾部 &ai / &ai(<backend>)）：
 * 由 b2b_originate 在 B 腿 LEG_CONFIRMED 后经 ai_backend_registry.c 的
 * wrapper ai_attach_call() 调用（本模块是 .so，主二进制看不到本符号）。
 *
 * 与 dp app "ai"（ai_app_exec）的差异：
 *   - 没有 app_ctx，也不走 dialplan；呼叫已由 originate 建好并接通；
 *   - 真实腿是 leg[1]，没有 A 腿 → 注入方向 tx_leg=0（发往 side 1=被叫）；
 *   - codec PT 取 leg[1].answer（200 OK）而不是 leg[0].offer。 */
static int ai_attach_call_impl(void *call_key, const char *backend)
{
    if (!call_key) return NSBC_INVAL;
    ai_store_t *st = &g_ai;
    if (!st->cfg.enabled || __atomic_load_n(&st->unloading, __ATOMIC_ACQUIRE)) return NSBC_ERR;

    b2b_call_t *b2b = (b2b_call_t *)call_key;
    int pt = ai_originate_audio_pt(b2b);
    llog(LOG_INFO, "ai", "attach(originate): leg[1] answer audio pt=%d backend='%s'",
         pt, (backend && backend[0]) ? backend : "");

    ai_session_t *s = ai_session_find_or_create(st, call_key, pt, "originate",
                                                backend ? backend : "", "");
    if (!s) {
        llog(LOG_WARN, "ai", "attach(originate): session create failed call=%p", call_key);
        return NSBC_NOMEM;
    }
    /* 单腿外呼：AI 的语音必须发往 side=1（被叫），故 tx_leg=0。
     * 会话线程/外部 agent 可能已开始读写，用 s->lock 保护字段更新。
     * ★ 先持 st->lock 确认 s 仍在 store（仍有链表引用）再锁 s->lock，防止极端并发退出时
     * 出 find_or_create 后 s 已被 reaper 释放而锁到已销毁的 mutex（UAF）。 */
    pthread_mutex_lock(&st->lock);
    if (ai_store_find_locked(st, call_key) == s &&
        !__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_lock(&s->lock);
        pthread_mutex_unlock(&st->lock);
        s->tx_leg = 0;
        pthread_mutex_unlock(&s->lock);
    } else {
        pthread_mutex_unlock(&st->lock);
        llog(LOG_WARN, "ai", "attach(originate): session closed before tx_leg set call=%p", call_key);
        return NSBC_NOENT;
    }

    llog(LOG_INFO, "ai", "attach(originate) ok call=%p tx_leg=0", call_key);
    return NSBC_OK;
}

/* ================================================================== */
/* init / fini                                                          */
/* ================================================================== */

static int ai_init(struct nsbc_ctx *ctx)
{
    memset(&g_ai, 0, sizeof(g_ai));
    pthread_mutex_init(&g_ai.lock, NULL);
    g_cfg_ptr = ctx->cfg;
    g_ai.ctx = ctx;

    /* 读配置 —— cfg_get_int 第3参数 long*, 第4参数 cfg_layer_t* 或 NULL
     * 默认值 1 作 fallback；cfg_get_int 成功（返回 0）则用 yaml 值覆盖。
     * 带 layer 诊断：如果被更高优先级层 overlay，log 会揭示来源。*/
    g_ai.cfg.enabled   = 1;      /* 默认启用 */
    g_ai.cfg.cust_leg_only = 1;  /* 默认只抓客户腿（过滤 AI 自己 TTS 的回流）*/
    g_ai.cfg.asr_tap = 0;        /* 默认吃 DSP 之后的音频：AEC+NS+AGC 去免提回音/噪声。
                                  * 历史默认 1 的根因是 AGC(+12dB) 把 G.711 顶到削顶；
                                  * 现在增益压到 6dB 并在链尾加了硬钳位，该原因已消除。
                                  * 需要退回原始 PCM 时配 asr_tap=1。*/
    /* DSP 链分量默认值：AEC + NS + AGC 全开，AECM 延迟按公网往返估 120ms */
    g_ai.cfg.dsp_aec      = 1;
    g_ai.cfg.dsp_ns       = 1;
    g_ai.cfg.dsp_agc      = 1;   /* 真自动增益：compressionGain>0 才有效 */
    g_ai.cfg.aec_delay_ms = 120;
    g_ai.cfg.ns_policy    = 1;   /* 1 = Low(12dB)，比 Mild 更适合免提环境噪声 */
    g_ai.cfg.agc_target_dbfs = 3; /* -3dBFS */
    g_ai.cfg.agc_gain_db     = 6; /* +6dB 温和自动增益（0dB 等于不放大）*/

    long tmp = 0;
    cfg_layer_t got_layer = CFG_L__COUNT;
    int rc = cfg_get_int(g_cfg_ptr, "ai_dialog.enabled", &tmp, &got_layer);
    if (rc == 0) {
        g_ai.cfg.enabled = (int)tmp;
        llog(LOG_INFO, "ai", "cfg_get_int ai_dialog.enabled=%ld (layer=%s, rc=%d)",
             tmp, cfg_layer_name(got_layer), rc);
    } else {
        llog(LOG_WARN, "ai", "cfg_get_int ai_dialog.enabled: rc=%d → keep default %d",
             rc, g_ai.cfg.enabled);
    }

    if (!g_ai.cfg.enabled) {
        llog(LOG_INFO, "ai", "disabled by config");
        return NSBC_OK;
    }

    /* ★ P1-14：启动专职会话回收线程（reaper），负责所有会话线程的 pthread_join。
     * 若上次 fini 因个别卡死线程超时未 join 掉 reaper（g_reap_started==1），直接复用。 */
    __atomic_store_n(&g_reap_shutdown, 0, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_reap_lock);
    g_reap_stop = 0;
    pthread_mutex_unlock(&g_reap_lock);
    if (!g_reap_started) {
        __atomic_store_n(&g_live_threads, 0, __ATOMIC_RELEASE);
        int rrc = pthread_create(&g_reap_th, NULL, ai_reaper_main, NULL);
        if (rrc != 0) {
            llog(LOG_ERR, "ai", "reaper pthread_create failed rc=%d — refuse init without reaper", rrc);
            return NSBC_ERR;
        }
        g_reap_started = 1;
    }

    /* 只抓客户腿开关：未配置时保持默认 1（启用）。配 0 可回退双腿抓音。*/
    {
        long v = 0;
        cfg_layer_t l = CFG_L__COUNT;
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.cust_leg_only", &v, &l) == 0) {
            g_ai.cfg.cust_leg_only = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.cust_leg_only=%ld (layer=%s)",
                 v, cfg_layer_name(l));
        }
        llog(LOG_INFO, "ai", "cust_leg_only=%d (1=只抓客户腿，0=双腿)", g_ai.cfg.cust_leg_only);
    }

    /* 送 ASR 音频取点：未配置时默认 1（DSP 之前，避免 AGC 削顶失真）*/
    {
        long v = 0;
        cfg_layer_t l = CFG_L__COUNT;
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.asr_tap", &v, &l) == 0) {
            g_ai.cfg.asr_tap = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.asr_tap=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        llog(LOG_INFO, "ai", "asr_tap=%d (1=DSP前原始PCM，0=DSP后AECM+NS+AGC)",
             g_ai.cfg.asr_tap);
    }

    /* DSP 链分量开关（仅 asr_tap=0 生效）。免提降回音/降噪的调参入口：
     *   ai_dialog.dsp_aec=0/1       AECM 回声消除（默认 1）
     *   ai_dialog.dsp_ns=0/1        WebRTC NS 降噪（默认 1）
     *   ai_dialog.dsp_agc=0/1       WebRTC AGC 数字增益（默认 0，防 G.711 削顶）
     *   ai_dialog.aec_delay_ms=N    AECM 期望回声往返延迟（默认 120ms）
     *   ai_dialog.ns_policy=0..3    NS 强度 0=6dB 1=12dB 2=18dB 3=21dB（默认 1）*/
    {
        long v = 0;
        cfg_layer_t l = CFG_L__COUNT;
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.dsp_aec", &v, &l) == 0) {
            g_ai.cfg.dsp_aec = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.dsp_aec=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.dsp_ns", &v, &l) == 0) {
            g_ai.cfg.dsp_ns = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.dsp_ns=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.dsp_agc", &v, &l) == 0) {
            g_ai.cfg.dsp_agc = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.dsp_agc=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.aec_delay_ms", &v, &l) == 0) {
            g_ai.cfg.aec_delay_ms = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.aec_delay_ms=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.ns_policy", &v, &l) == 0) {
            g_ai.cfg.ns_policy = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.ns_policy=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.agc_target_dbfs", &v, &l) == 0) {
            g_ai.cfg.agc_target_dbfs = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.agc_target_dbfs=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        if (cfg_get_int(g_cfg_ptr, "ai_dialog.agc_gain_db", &v, &l) == 0) {
            g_ai.cfg.agc_gain_db = (int)v;
            llog(LOG_INFO, "ai", "cfg ai_dialog.agc_gain_db=%ld (layer=%s)", v, cfg_layer_name(l));
        }
        llog(LOG_INFO, "ai",
             "dsp: aec=%d ns=%d(policy=%d) agc=%d(target=-%ddBFS gain=%ddB limiter=on)"
             " aec_delay=%dms (仅 asr_tap=0 生效)",
             g_ai.cfg.dsp_aec, g_ai.cfg.dsp_ns, g_ai.cfg.ns_policy,
             g_ai.cfg.dsp_agc, g_ai.cfg.agc_target_dbfs, g_ai.cfg.agc_gain_db,
             g_ai.cfg.aec_delay_ms);
    }

    /* 拿 bridge_mgr —— REQUIRED signaling 先 init，这里桥一定已建 */
    g_ai.bridge = sig_bridge_instance();
    if (!g_ai.bridge) {
        llog(LOG_ERR, "ai", "bridge_mgr null");
        ai_reaper_stop_sync();   /* init 失败回收已启动的空闲 reaper，防线程泄漏 */
        return NSBC_ERR;
    }

    /* 注册 rec_feed hook（不碰 signaling 的录音主槽） */
    g_ai.bridge_hook = bridge_add_rec_feed_hook(g_ai.bridge, ai_rec_feed, &g_ai);
    if (!g_ai.bridge_hook) {
        llog(LOG_ERR, "ai", "bridge_add_rec_feed_hook failed");
        ai_reaper_stop_sync();
        return NSBC_ERR;
    }
    llog(LOG_INFO, "ai", "hook registered on bridge %p", (void *)g_ai.bridge);

    /* P0-2: 注册 dp application "ai" —— 让拨号计划能精准启用 AI 对话
     * nsbc.yaml dialplan.rules: "ai:0:ivr_ai" → 执行 app_chain 里的 "ai" app
     * ai_app_exec 里会启动 per-call ai_session（比全局 hook 更精准）*/
    app_reg_t *reg = dp_sleep_app_reg();
    if (reg) {
        app_desc_t ai_desc = {
            .name = "ai",
            .help = "启动 AI 对话 session（纯媒体桥接：抓流/转码/注入/转人工）",
            .fn   = ai_app_exec,
            .ud   = &g_ai,
        };
        int arc = app_register(reg, &ai_desc);
        llog(arc == NSBC_OK ? LOG_INFO : LOG_WARN, "ai",
             "app_register(ai) rc=%d", arc);
    } else {
        llog(LOG_WARN, "ai", "dp_sleep_app_reg() null — ai dp app 未注册");
    }

    /* P0-1: 注册 call_destroy hook —— 呼叫结束时主动关 per-call session 线程
     * （避免线程空转直到进程退出）*/
    int hrc = b2b_call_destroy_add(ai_on_call_destroy, &g_ai);
    llog(hrc == NSBC_OK ? LOG_INFO : LOG_WARN, "ai",
         "b2b_call_destroy_add rc=%d", hrc);

    /* register pass-through public API function pointers
     *
     * 为什么需要：ai_dialog 编译成 mod_ai_dialog.so，主二进制链接器看不到 .so 里的符号。
     * 主二进制的 ai_backend_registry.c 里有 wrapper ai_set_producer/ai_get_rx_audio/
     * ai_send_tx_audio/ai_request_transfer，内部通过这里注册的函数指针转发。 */
    {
        ai_passthrough_fns_t fns = {
            .set_producer     = ai_set_producer,
            .get_rx_audio     = ai_get_rx_audio,
            .send_tx_audio    = ai_send_tx_audio,
            .request_transfer = ai_request_transfer,
            .attach           = ai_attach_call_impl,
        };
        int prc = ai_passthrough_register_fns(&fns);
        llog(prc == NSBC_OK ? LOG_INFO : LOG_WARN, "ai",
             "passthrough_register rc=%d", prc);
    }

    return NSBC_OK;
}

static void ai_fini(struct nsbc_ctx *ctx)
{
    (void)ctx;
    llog(LOG_INFO, "ai", "ai_dialog fini");

    /* 1. 先置 unloading：ai_app_exec / ai_rec_feed / ai_on_call_destroy / attach / find_or_create
     * 所有入口见 unloading=1 立即拒绝，不再产生新会话或新引用 */
    __atomic_store_n(&g_ai.unloading, 1, __ATOMIC_RELEASE);

    /* 2. 注销 dialplan "ai" app：app_registry_unload_wait 先置 app->unloading=1 阻止新调用、
     * 有界等待 refcnt 归零后从注册表 swap 删除（name/help 为 .so 内字符串指针，必须移除） */
    app_reg_t *reg = dp_sleep_app_reg();
    int arc = reg ? app_unregister(reg, "ai") : NSBC_NOENT;
    llog(arc == NSBC_OK || arc == NSBC_NOENT ? LOG_INFO : LOG_WARN, "ai",
         "app_unregister(ai) rc=%d", arc);

    /* 3. unregister passthrough fns（registry 自带 refcnt+cond 排空） */
    ai_passthrough_unregister();

    /* 4. 卸载 call_destroy hook */
    b2b_call_destroy_rm(ai_on_call_destroy, &g_ai);

    if (g_ai.bridge_hook && g_ai.bridge) {
        bridge_remove_rec_feed_hook(g_ai.bridge, g_ai.bridge_hook);
        g_ai.bridge_hook = NULL;
    }

    /* 先持锁标记所有 session 退出，再在锁外 join：
     * 线程退出路径会调 ai_set_producer() 反向获取 g_ai.lock，原实现持锁
     * pthread_join 在存在活跃 AI 会话时必然死锁；且 join 成功后线程已自行
     * 从链表摘除并 free(session)，原实现随后再 free 一次是双重释放。
     * ★ P1-14 改为 reaper 模型：fini 只原子置 closing=1/running=0 并做幂等 unlink
     * （释放链表引用），不在 g_ai.lock 内 join，也绝不再手动 ai_dsp_free/free(s)
     * （否则与线程退出清理 / reaper 的 ai_session_unref 双重释放！）。
     * 各会话线程退出时自行在 s->lock 内释放 dsp/转码器、b2b_call_put(call_ref)、
     * 投递 reaper 并归还线程引用；reaper pthread_join 完成后归还最后引用释放 s。 */
    pthread_mutex_lock(&g_ai.lock);
    for (ai_session_t *s = g_ai.head; s; ) {
        ai_session_t *nx = s->next;   /* unlink 会清 s->next，先保存后继 */
        __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
        ai_store_unlink_locked(&g_ai, s);
        s = nx;
    }
    pthread_mutex_unlock(&g_ai.lock);

    /* 轮询等待所有会话线程走完退出收尾（正常 20ms tick 下几十~百毫秒内归零，上限 2s）。
     * 每轮顺带清理轮询期间并发新挂进 store 的会话。 */
    int waited_ms = 0;
    while (__atomic_load_n(&g_live_threads, __ATOMIC_ACQUIRE) > 0 && waited_ms < 2000) {
        pthread_mutex_lock(&g_ai.lock);
        for (ai_session_t *s = g_ai.head; s; ) {
            ai_session_t *nx = s->next;
            __atomic_store_n(&s->closing, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&s->running, 0, __ATOMIC_RELEASE);
            ai_store_unlink_locked(&g_ai, s);
            s = nx;
        }
        pthread_mutex_unlock(&g_ai.lock);
        nanosleep((const struct timespec[]){{0, 20 * 1000 * 1000}}, NULL);
        waited_ms += 20;
    }

    int live_left = __atomic_load_n(&g_live_threads, __ATOMIC_ACQUIRE);
    /* 给 b2b_hooks 栈快照已摘出但尚未进入 wrapper 的调用留短暂进入窗口，再等待在飞回调归零 */
    nanosleep((const struct timespec[]){{0, 50 * 1000 * 1000}}, NULL);
    for (int w = 0; w < 100; ++w) {
        if (__atomic_load_n(&g_end_inflight, __ATOMIC_SEQ_CST) == 0) break;
        nanosleep((const struct timespec[]){{0, 10 * 1000 * 1000}}, NULL);
    }
    int end_left = __atomic_load_n(&g_end_inflight, __ATOMIC_SEQ_CST);

    if (arc != NSBC_OK && arc != NSBC_NOENT) {
        /* app 项仍留在主二进制注册表（含指向本 .so 的 fn/name/help）：必须保持映射不卸载 */
        ai_keep_self_mapped("dialplan app still registered");
    }
    if (live_left == 0 && end_left == 0 && (arc == NSBC_OK || arc == NSBC_NOENT) && !g_ai_keep_handle) {
        /* 所有线程均已完成 schedule_reap 与线程引用归还：reaper 排空队列（join 均立即返回）后退出 */
        ai_reaper_stop_sync();
        pthread_mutex_lock(&g_ai.lock);
        /* 线程超时未退出：不释放，避免 UAF（进程即将退出）
         * 线程从未启动的 session 也可能已被媒体线程建过转码器，需一并释放
         * —— 以上两条旧手动 free 兜底逻辑已废弃（原注释保留备查）：超时未退出/未启动 session
         * 均不再由 fini 直接 free，统一走引用计数 ai_session_unref，彻底消灭 double free/UAF。 */
        g_ai.head = NULL;
        for (int i = 0; i < AI_STORE_BUCKETS; ++i)
            g_ai.htab[i] = NULL;
        __atomic_store_n(&g_ai.hcount, 0, __ATOMIC_RELAXED);
        /* 保持 unloading=1 与 g_ai.lock 可用、不整体 memset/destroy：
         * 防止 b2b_hooks 栈快照晚到的 call_destroy 回调在 dlclose 前进入时看到 unloading=0 或已销毁锁。
         * g_ai.head/htab/hcount 已清空，无残留会话内存引用。 */
        pthread_mutex_unlock(&g_ai.lock);
    } else {
        /* 极端情况：个别会话线程卡在同步调用超过 2s 仍未退出，或 app/hook 尚有在飞回调。
         * 置 g_reap_shutdown=1 使这些晚退出线程在 schedule_reap 时跳过投队列、靠自身
         * ai_session_unref 自释放 s（无引用时直接 free，无 UAF）；保留 reaper 线程休眠待命
         * （不销毁 g_ai.lock，保证晚退出线程锁 st->lock / unlink 依然合法）。
         * 关键：modmgr_unload 随后会 dlclose 本模块 —— 必须额外 dlopen 自映射保持代码常驻，
         * 否则残留线程、reaper 或 app 回调一执行即跳转到已 unmap 地址崩溃。 */
        llog(LOG_WARN, "ai",
             "fini: live_threads=%d end_inflight=%d app_rc=%d — keep .so mapped and self-cleanup",
             live_left, end_left, arc);
        pthread_mutex_lock(&g_reap_lock);
        __atomic_store_n(&g_reap_shutdown, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_reap_lock);
        ai_keep_self_mapped("residual threads or callbacks at unload");
    }
}

/* deps：signaling 必须先 init（桥接层） */
static const char *ai_deps[] = { "signaling", NULL };

NSBC_MOD_CAT(ai_dialog, 1, MOD_L_FINAL, 0, MOD_CAT_AI, ai_deps, ai_init, NULL, NULL, ai_fini);

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
