#ifndef NSBC_BRIDGE_INTERNAL_H
#define NSBC_BRIDGE_INTERNAL_H

/* Media Bridge 模块内部共享声明（仅限 src/media/bridge/{media_bridge,bridge_*}.c 使用，
 * 不对外暴露至 src/include/）。
 */

#include "nsbc_common.h"
#include "media_bridge.h"
#include "sdp.h"
#include "rtp.h"
#include "srtp_session.h"
#include "media_codec.h"
#include "video_xcode.h"
#include "rtp_reasm.h"
#ifdef NSBC_WITH_OPENSSL
#include "openssl_compat.h"
#endif
#include "dtls_srtp.h"
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

/* 编译期校验：bridge_call_view 拷贝 SRTP material 时依赖两者相等 */
_Static_assert(MB_SRTP_MATERIAL_MAX == SRTP_KEY_MAX,
               "MB_SRTP_MATERIAL_MAX must equal SRTP_KEY_MAX");

#define BR_SHARDS 64
#define SSRC_MAP_N 16
#define RELAY_BUF 4096  /* 容纳 DTLS Certificate 与大视频包，接收配 MSG_TRUNC 判定截断丢弃 */
#define MB_REC_HOOK_MAX 4

/* AI 注入预锁存缓冲（BUG-A：AI 首句丢失）
 *
 *  场景：local_media 单腿（AI 内循环）时，SDP 的 c= 地址由软电话自己填写，
 *  可能是外网地址或 NAT 前的私网地址（实测 1005 软电话写公网 112.64.68.227），
 *  而真实 RTP 源是 10.0.0.137:54428。bridge_send_raw 在 comedia latch 建立
 *  之前按 SDP 地址盲发，这段时间（实测 ~2.4s）AI 的 RTP 全部黑洞 →
 *  客户听不到开场白前半句。
 *  修法：latch 未建立时把注入帧按序缓存，latch 建立后的第一次注入调用整段
 *  冲刷。代价是开场白整体延后 ≈ 缓冲时长；治本仍需软电话填写可达的 SDP 地址。
 *  槽尺寸按 8kHz PCM16 20ms（320B payload）留一倍余量。 */
#define MB_INJ_SLOT_MAX 384         /* 12B RTP 头 + 320B PCM16@8k 20ms + SRTP 尾 + 余量 */
#define MB_INJ_SLOTS    160          /* 160 × 20ms = 3.2s（实测 latch 约 2.4s 才建立） */
#define MB_INJ_GIVEUP_MS 4000        /* 超时仍未 latch：放弃缓冲，回退盲发 */
/*  锁存后补发限速：每次 bridge_send_raw 最多补发这么多帧（+当前帧），
 *  即 3 倍速排出积压。绝不能一次把上百帧灌出去——实测终端（1005）
 *  抖动缓冲会把瞬时突发的早期包直接丢弃，客户仍听不到开场白前半句。 */
#define MB_INJ_FLUSH_PER_CALL 2

/* M1 视频帧 hook 的回调上下文 —— vid_reasm / rec_xcode / tap 回调用 */
typedef struct vid_hook_ud {
    struct cnode *node;
    int           side;
    codec_id_t    cid;    /* tap 实例：源编码（写 BUG_VIDEO_AU 用） */
} vid_hook_ud_t;

struct mb_retire_node;  /* 前置声明到文件作用域，确保与 media_bridge.c 定义同一 tag 类型 */
typedef struct cnode {
    struct cnode *next;
    void *call; /* 不透明呼叫键（b2b_call_t*），仅比较/哈希，禁止解引用 */
    rtp_relay_t *relay;
    mb_mode_t mode;
    char a_ip[64];
    uint16_t a_port; /* A 的 SDP 媒体地址（peer A） */
    /*  per-call NAT 公网 RTP IP（REQ-NAT-002）——offer_hook 里从 profile 回调查一次，
     * 缓存到这里，answer_hook 直接复用。空=关闭 NAT（用 local_ip 做 SDP rewrite fallback）。 */
    char external_rtp_ip[64];
    /*  端点 WebRTC 标志——从原始 offer SDP 媒体层分析得出，
     * 独立于 dtls[]（dtls[] 在 Phase C SRTP_RELAY 模式下双侧都创建，
     * 不再能区分端点类型）。offer_hook 里设置，answer_hook 读取。 */
    uint8_t a_ws;  /* A 侧端点是否 WebRTC（有 DTLS-SRTP SDP） */
    uint8_t b_ws;  /* B 侧端点是否 WebRTC */
    /*  A 原始 offer 的 m= 段数 —— answer_hook 按 RFC 3264 把 answer
     * 截断到相同段数（offer_hook 为 WebRTC B 追加的 rejected video
     * 会被浏览器回显回来，多出的段不能发给只 offer 了 audio 的 A）。 */
    uint8_t a_mlcount;
    /*  每腿独立 SDP 终结（第 1 项）：
     *  a_offer_sdp 保存 A 的原始 offer，answer_hook 据此重建"回给 A 的 answer"，
     *  只宣告 SBC 与 A 真正协商的音频 codec；neg_* 是定型后的双向音频对，
     *  bridge_confirm 直接采用，避免再按启发式重新推导导致两腿不一致。
     *  neg_* 在 offer/answer hook 中更新，媒体线程只读。 */
    char              *a_offer_sdp;
    size_t             a_offer_len;
    /*  B 发起 re-INVITE 的对称终结：b_offer_sdp 保存 B 的原始 offer，
     *  answer_rev_hook 据此重建"回给 B 的 answer"（只宣告 B 侧最终 codec），
     *  neg_* 语义不变（side0=A / side1=B），bridge_confirm 直接采用。 */
    char              *b_offer_sdp;
    size_t             b_offer_len;
    /*  B 的原始 answer（SBC 发出 offer、B 应答）。leg=1 的 fmtp/解码参数
     *  （如 H.264 sprop-parameter-sets）从这里取；bridge_answer_hook 每次
     *  收到原始 200 OK 覆盖并置 b_answer_fresh，bridge_confirm 消费一次后
     *  清 0，release 释放。 */
    char              *b_answer_sdp;
    size_t             b_answer_len;
    uint8_t            b_answer_fresh; /* 1=b_answer_sdp 是本轮 answer hook 的原始 SDP */
    uint8_t            rev_pending;  /* 1=已收 B 的 offer，等待 A 的 answer 回 B */
    uint8_t            neg_valid;   /* 1=音频 codec 已终结定型 */
    uint8_t            neg_a_pt;    /* 朝 A（side 0）的音频 PT */
    uint8_t            neg_b_pt;    /* 朝 B（side 1）的音频 PT */
    codec_id_t         neg_a_cid;
    codec_id_t         neg_b_cid;
    uint8_t            neg_a_te;    /* A 侧 telephone-event PT（0=未协商） */
    uint8_t            neg_b_te;    /* B 侧 telephone-event PT（0=未协商） */
    /* REQ-DTLS-001：DTLS-SRTP 终结器，按 relay 物理侧索引：
     * Phase C 后 SRTP_RELAY 模式双侧都创建（relay 做 DTLS demux），
     * 与端点类型无关。明文侧（BYPASS/双明文）恒 NULL。 */
    void *dtls[2];
    /*  G.711 转码会话（REQ-TRANS-004 P0）—— per-direction:
     * transcode[side] 处理 "从 side 来的 RTP → 转码后发往 other"
     * 例：side=0（A→B）transcode 把 A 腿发的 PCMU 转成 PCMA 给 B 腿。
     * MB_TRANSCODE 模式下由 bridge_confirm 创建，bridge_release_call 释放。 */
    transcode_sess_t *transcode[2];
    codec_id_t         src_codec[2]; /* 每侧实际发的 codec（运行时动态识别） */
    codec_id_t         dst_codec[2]; /* 对侧期望的 codec（从 answer SDP 提取） */
    uint8_t            pt_allowed[2][8]; /* 每侧允许通过的 PT（从 answer SDP fmt-list） */
    int                pt_allowed_count[2];

    /* 逐腿音频 codec 快照：side 0=offer(A)/1=answer(B)。
     * 运行时用 audio_pt[side] 校验入包 PT 是否属于该腿音频 codec，
     * 保证视频 PT / 未知 PT 永不进入音频转码器。 */
    uint8_t            audio_pt[2][8];
    codec_id_t         audio_cid[2][8];
    int                audio_n[2];
    /* 每腿 payload map（§2.2）：名字做主键、PT 做索引，含旁路载荷
     * （telephone-event/CN/red/rtx）。bridge_confirm 构建后媒体线程只读；
     * 用于零转码 relay 判定（含 fmtp 兼容）与旁路载荷 PT 重写。 */
    leg_payload_t      pmap[2][8];
    int                pmap_n[2];
    /* 音频转码计划：入包 PT（源腿）/ 出包 PT（目标腿协商值）。
     * xcode_dst_pt 取代 default_pt 猜测，保证多 PT 协商时输出正确。 */
    uint8_t            xcode_src_pt[2];
    uint8_t            xcode_dst_pt[2];
    int                xcode_sig[2];   /* 计划签名，re-INVITE 变更检测 */
    /* 被 re-INVITE 替换的旧会话：媒体线程可能仍在读，延迟到 release 释放 */
    transcode_sess_t  *xcode_retired[8];
    int                n_xcode_retired;

    uint8_t            video_pt_allowed[2][8];
    int                video_pt_allowed_count[2];
    /*  抓图/录制入包白名单：保留该腿 m-line 的**完整**视频 PT 集合，不随逐腿
     *  终结收窄。浏览器常按自己的 PT 发视频（与 SBC 选定的 PT 不同），若这里
     *  也用收窄后的单 PT 白名单，该腿抓图/录制会永远收不到帧 → 只有单边图。 */
    uint8_t            vid_feed_pt[2][8];
    int                vid_feed_pt_n[2];
    /*  视频逐腿终结（H264/H265/VP8/VP9 互转，REQ-TRANS-VIDEO-002）：
     *  neg_v_* 由 answer hook 写入，bridge_confirm 据此创建 video_xcode。
     *  两条腿 codec 不同 → 转码；相同但 PT 不同 → 仅改 RTP 头 PT。 */
    uint8_t            neg_v_valid;
    uint8_t            neg_v_a_pt;
    uint8_t            neg_v_b_pt;
    codec_id_t         neg_v_a_cid;
    codec_id_t         neg_v_b_cid;
    video_xcode_t     *vxcode[2];       /* side 发来的视频 → 转码后发对侧 */
    int                vxcode_sig[2];
    uint8_t            vxcode_src_pt[2];
    uint8_t            vxcode_dst_pt[2];
    video_xcode_t     *vxcode_retired[8];
    int                n_vxcode_retired;
    uint8_t            video_rewrite_active[2];
    uint8_t            video_rewrite_src_pt[2];
    uint8_t            video_rewrite_dst_pt[2];
    /* M1 视频录制：H.264 RTP 重组器（bridge_confirm 检测到 H.264 时创建，
     * bridge_release_call 销毁）。side=0 = A 腿方向（录制 A→B 视频）。 */
    vid_reasm_t       *vid_reasm[2];
    vid_hook_ud_t      vid_ud[2];
    /*  M2 视频录制：VP8/VP9/H.265 腿的“录制定向转码”（src=该腿 codec → H.264）。
     *  重编码 AU 经 au sink 直接喂 rec_feed_video，输出仍是 .h264，
     *  由 stop 时的 ffmpeg 后处理合成 mp4。与 vid_reasm 按腿二选一。 */
    video_xcode_t     *rec_xcode[2];
    int                rec_xcode_sig[2];
    uint8_t            rec_xcode_pt[2];
    vid_hook_ud_t      rec_ud[2];
    /*  观察实例（tap）：非 H.264 且没有通话转码时也建立（同编码可直通），
     *  只解包不改写媒体流，源编码 AU 直接投递给 media_bug 供抓图使用。 */
    video_xcode_t     *tap_xcode[2];
    int                tap_xcode_sig[2];
    uint8_t            tap_xcode_pt[2];
    vid_hook_ud_t      tap_ud[2];
    /*  PT rewrite：同 codec 不同 PT（如 WebRTC G729 PT=96 → SIP G729 PT=18）
     * 只改 RTP header 的 PT 字节，不做 PCM 往返转码。比 transcode 快得多。 */
    struct { uint8_t src_pt; uint8_t dst_pt; } pt_rewrite[2];
    int pt_rewrite_active[2];
    /*  单腿本地媒体（AI 内循环）：无 B 腿，bridge_send_raw 一律发回 A 侧 */
    uint8_t local_media;
    /*  会议腿视频 tap：1=该腿视频 RTP 交给 conf_engine（SFU 转发）。
     * 只由 conf_engine_attach 打开，热路径只读一个字节。 */
    uint8_t conf_video;
    /*  2026-10-16 诊断：transcode_seen 从 static __thread 改 per-call，
     * 避免长寿命媒体线程跨呼叫累积导致短通话（~400 包）永远碰不到 %1000 阈值。 */
    int transcode_seen_diag[2];
    /*  诊断：入包 audio PT 不在该腿协商集合（信令与媒体 PT 不一致）。
     *  典型：信令协商 PCMA(8)，浏览器实际发 PCMU(0)。只告警不丢包。 */
    int audio_badpt_diag[2];
    /*  RFC 3312 Precondition 前提条件门控——offer_hook 解析 offer SDP 置位
     * precond_active（1=Require precondition 或 a=des:qos mandatory），
     * answer_hook 解析 answer SDP 置位 precond_met（1=a=curr 覆盖所有 mandatory des）。
     * relay_recv_one 转发前检查：precond_active && !precond_met → 丢包。 */
    uint8_t precond_active;
    uint8_t precond_met;
    /*  DTMF RFC4733 — 每侧实际协商的 telephone-event 载荷 PT（0=未协商）。
     * bridge_confirm 从 answer SDP 的 rtpmap 里提取 enc="telephone-event" 时填入。
     * relay_recv_one 里 pkt.pt == dtmf_pt[side] 时走 DTMF 专用分支：
     *   rtp_parse_dtmf → dtmf_rx_on_rfc4733 → ivr_on_dtmf(call->ivr_sess, digit)
     * 转发 continue（避免对端也收到 RFC4733 包重复解析）。 */
    uint8_t   dtmf_pt[2];     /* 每侧 telephone-event PT；0=未协商 */
    void     *dtmf_rx[2];    /* dtmf_rx_t* 每侧去重器；0=未创建 */
    /*  re-INVITE media_update 方向门控 — bridge_confirm 每次被调用时
     * 从新 SDP 解析填入，relay_recv_one 转发前读取：
     *   dir[X]=SENDONLY(3)/SENDRECV(2) → X 能发 RTP → 允许
     *   dir[X]=RECVONLY(4)/INACTIVE(5) → X 不能发/hold → 丢包
     * legacy hold (c=0.0.0.0) 在 bridge_confirm 里强制 INACTIVE */
    sdp_dir_t dir[2];
    /* ★ P1-14 RCU: 媒体线程无锁读取 cnode 数组字段时的 seqlock 版本号 */
    uint64_t version;
    /* 就地替换的 vid_reasm / dtmf_rx 退役延迟释放链（仅 shard 锁内增，cnode 销毁时统一释放） */
    struct mb_retire_node *retire_list;
} cnode_t;

typedef struct {
    pthread_mutex_t lock;
    cnode_t *head;
} br_shard_t;

/* REQ-AI-001：rec_feed_fn 动态 hook 槽（ai_dialog 等可选模块运行时注册，
 * 不碰 mb_cfg_t.rec_feed_fn 主槽（signaling 创建时设的 recording 回调保持不变）。
 * 媒体线程在调用 cfg.rec_feed_fn 之后，遍历 rec_hooks 链表逐个调用。
 * 链表挂在 bridge_mgr 上，pthread_mutex 保护增删；遍历前持 r->m->cfg.rec_feed_fn
 * 调用已经离开 bridge 内部状态锁——hook 链表遍历用自己的锁保护安全。 */
typedef struct mb_rec_hook {
    void (*fn)(void *ud, void *call_key, const void *payload, size_t len, int leg, int pt);
    void *ud;
    unsigned refs; /* P1-2: 原子引用计数（__atomic_* 访问），不再依赖每包加锁 */
    struct mb_rec_hook *next;
} mb_rec_hook_t;

struct bridge_mgr {
    mb_cfg_t cfg;
    br_shard_t sh[BR_SHARDS];
    pthread_mutex_t rec_hook_lock;  /* 保护下方 hook 链表增删 */
    pthread_cond_t rec_hook_cond;   /* 等待已摘除 hook 的在途回调结束 */
    mb_rec_hook_t *rec_hooks;       /* AI dialog / 未来 transcript 等可选订阅 */
    /* P1-2：正在等待注销的线程数。为 0 时热路径完全不碰 cond/lock，
     * 仅在确有等待者且引用计数归零时才加锁 broadcast。 */
    int rec_hook_waiters;
};

/* ------------------------------------------------------------------ */
/* SSRC 出向重写映射                                                    */
/* ------------------------------------------------------------------ */
typedef struct {
    uint32_t in;
    uint32_t out;
    int used;
} smap_entry_t;

typedef struct {
    smap_entry_t e[SSRC_MAP_N];
    uint8_t hint;   /* 上次命中槽 — 稳定音频流 O(16)→O(1) */
} smap_t;

/*  REQ-VQ-001：RTP seq 跟踪按 SSRC 分槽
 * 之前 d_last_seq[side] 单槽被 audio + rejected video 交替污染，
 * 6 秒内 fake lost=32974、exp=34002——完全不可用。
 * 改为每个 side 最多 SEQ_SLOTS 个 SSRC 独立跟踪，OAM 汇总时累加。 */
#define SEQ_SLOTS 8
typedef struct {
    uint32_t ssrc;
    uint16_t last_seq;
    uint32_t expected;  /* relay_cb 单线程写 __atomic_fetch_add；OAM __atomic_load_n 读 */
    uint32_t lost;      /* 同上 */
    int      primed;
} seq_track_t;

/* ------------------------------------------------------------------ */
/* relay 实例                                                           */
/* ------------------------------------------------------------------ */
struct rtp_relay {
    bridge_mgr_t *m;
    reactor_t *home_reactor;  /* P3: relay 归属的 reactor（arm 时路由选定，stop 时用） */
    cnode_t *node;
    int fd_rtp[2];
    int fd_rtcp[2];
    uint16_t rtp_port[2]; /* 端口表回收凭据（不依赖 socket 名） */
    /*  明文腿的独立视频 RTP/RTCP 通道（每 m-line 一个端口）。
     *  WebRTC 腿一条 BUNDLE 传输共用 fd_rtp/fd_rtcp，这里恒 -1。
     *  原因：audio/video 两个 m-line 若同端口，对端会自行把 video 挪到
     *  port+2，正好落到对侧 socket 上被当成 SRTP 解密而丢弃。 */
    int fd_vrtp[2];
    int fd_vrtcp[2];
    uint16_t vrtp_port[2];
    nsbc_sa_t peer[2];  /* 配置期望对端（可空：纯 latching） */
    int have_peer[2];
    nsbc_sa_t latch[2];
    int latched[2];
    /*  明文腿视频流的独立 peer/latch。audio/video 是两个独立 m-line 端口，
     *  共用一个 latch 会让视频源端口覆盖音频目标端口（反之亦然）——
     *  表现为"音频发到视频端口/视频发到音频端口" → 单向无声、黑屏。 */
    nsbc_sa_t vlatch[2];
    int vlatched[2];
    /*  视频 RTCP 源（明文腿）：NAT 后 RTCP 端口与 SDP 的 RTP+1 无关，
     *  只能从实际到达 fd_vrtcp 的 RTCP/STUN 源学习（实测 Linphone
     *  SDP 52633 被 NAT 映射成 38160）。RTP 目标单独存 vlatched，
     *  两者互不污染：把 RTP 发到 RTCP 端口同样会整段丢包。 */
    nsbc_sa_t vrlatch[2];
    int vrlatched[2];
    nsbc_sa_t vpeer[2];       /* SDP video m-line 的地址（NAT 前） */
    int vhave_peer[2];
    /*  视频 NAT 回退（明文腿）：SDP 视频地址是私网（服务器不可达）时，
     *  用音频 comedia latch 的公网 IP + SDP 视频端口作为发送目标。
     *  媒体线程单线程写，无需加锁。 */
    nsbc_sa_t vnat_fb[2];
    int vnat_fb_logged[2];
    ssrc_policy_t pol[2];
    smap_t map[2];
    uint64_t pkts, drops;
    /* REQ-DTLS-001：per-side SRTP 会话（该侧 dtls_server ESTABLISHED 后
     * 经 dtls_server_take_srtp() 导出挂这里）。哪一侧是 WebRTC 由
     * cnode_t.dtls[side] 非空标识（A 或 B 均可能，双 WebRTC 时两侧都有）；
     * 无 dtls 的侧恒 NULL 明文。 */
    nsbc_srtp_sess_t *srtp[2];
    /* OAM 诊断槽（REQ-MEDIA-SEC-003⑤/REQ-OBS-010）：媒体线程写、
     * bridge_call_view 读，全部 __atomic；view 不持 relay 引用锁。 */
    int d_latched[2];
    uint32_t d_in_ssrc[2];   /* 入向学习主源（0=未学习） */
    uint32_t d_out_ssrc[2];  /* 重写后发往对侧的主源 SSRC */
    /*  REQ-MEDIA-SSRC-004：mixed-mode（一侧 WebRTC、一侧明文）时，发往
     *  WebRTC 腿的音频 SSRC 在 relay_start 预分配并固定，answer SDP 里
     *  用 a=ssrc 宣告同一个值。此前 SSRC 由 smap 在收到首包时才随机分配，
     *  answer 阶段无从得知 → 无法宣告 a=ssrc（JSEP/SKILL §4.2）。[source side] */
    uint32_t plan_out_ssrc[2];
    int d_have_rr[2];
    uint32_t d_rr_frac[2], d_rr_lost[2], d_rr_jitter[2];
    /* RTP seq-gap 本地丢包计数（按 SSRC 分槽，避免多 SSRC 交替污染） */
    seq_track_t seq[2][SEQ_SLOTS];
    uint32_t d_rtp_jitter_ticks[2]; /* RTP 时钟 tick 原 jitter（未换算 ms，仅 RTCP 旁证） */
    /* REQ-MEDIA-SEC-003⑤ P0：SSRC↔CNAME 绑定（SDES CNAME）；
     * 媒体线程写，relay 侧 [0]朝A/[1]朝B。 */
    char d_cname[2][64];
    int d_have_cname[2];
    /*  RACE-FIX: arm 标志。rtp_relay_start 只 open fd + alloc port，
     * 延迟到所有初始化完成后 rtp_relay_arm 才 reactor_add。
     * rtp_relay_stop 里 arm=0 时跳过 reactor_del（fd 还没注册）。 */
    int armed;
    /*  P0-2 RACE-FIX: rtp_relay_stop 置 dead=1，relay_recv_one 循环每次检查
     * 并立即退出。解决 "reactor_call del fd 返回后，已进入 relay_recv_one 的
     * for(;;) 循环还在内核队列剩余数据包 → bridge_release_call free(r) 时
     * relay_recv_one 还在访问 r→node → UAF"。ARMED 置 0 在 reactor_call 之前。 */
    _Atomic int dead;
    /* REQ-ORIGINATE-003 &echo 实现：RTP 环回 mode。
     * 置 1 后 relay_recv_one 把收到的包发回同一侧（side→side），
     * 而非正常的 side→other。两侧各自环回自己的 peer。 */
    int echo_mode;
    /* P2-18：原函数级 static 的诊断计数 / PLI 限频，改为呼叫私有。
     * relay 在 relay_recv_one 内单线程访问，无需额外锁。 */
    int diag_any_seen[4];      /* 2 side × (rtp + rtcp) */
    uint64_t last_pli_ms[2];
    /*  本侧入向视频流的原始 SSRC（重写前的值）。
     *  用途：对端发来的 PLI 里的 media SSRC 是 SBC 出向后重写的值，
     *  原样转发给源端会被忽略（源端不认识该 SSRC）→ 收不到关键帧。
     *  这里记录原始 SSRC，收到 PLI 时用它重新生成一条发给源端。 */
    uint32_t vid_ssrc[2];
    /* §3.4 snapshot：控制线程置位，媒体线程在下一包视频时发 PLI。
     * 避免控制线程直接调用 SRTP/socket（与媒体线程共享 session 非线程安全）。 */
    uint8_t  pli_req[2];
    /*  2026-11-22：SENDTO / SRTP 失败诊断改 per-call 计数（原来用
     *  _Thread_local 前 5 条，长寿命媒体线程第二通电话就永远打不出日志，
     *  导致无法判断"音频到底转发到哪"。 */
    uint32_t diag_sendto[2];   /* 每侧已打印的 SENDTO 条数 */
    uint32_t diag_srtp_fail[2];/* 每侧 SRTP unprotect 失败计数 */
    uint32_t diag_vrx[2];      /* 每侧已打印的 VIDEO_RX 条数 */
    uint32_t diag_vrx_nox[2];  /* 视频 PT 到了但没有 vxcode 的计数 */
    uint32_t diag_vdrop[2];    /* 未协商视频 PT 的丢弃计数（不再按音频透传） */
    uint32_t diag_vsniff[2];   /* 视频载荷指纹采样次数（每侧前 3 包） */
    uint32_t diag_vkf[2];      /* 视频流起始主动请求关键帧的次数 */
    /*  视频 seq 缺口 → 代接收端向源腿补发 PLI（见 relay_recv_one 的
     *  VIDEO_GAP 分支）。根因：Linphone 这类 SIP 终端基本不发 PLI/FIR
     *  （现场抓包 A 侧视频 RTCP 只有 SR，RTCP_FB=0），WebRTC 源端又只在
     *  收到 PLI 时才重出 IDR。中继链路一旦丢包，接收端参考帧链永久断裂，
     *  画面就"前段正常、之后定格"。每侧独立跟踪，SSRC 变化即重新同步，
     *  补发限频 2 秒（PLI 会让源端整帧重编，过密会拉高码率）。 */
    uint32_t vgap_ssrc[2];
    uint16_t vgap_last_seq[2];
    uint8_t  vgap_primed[2];
    uint64_t vgap_pli_ms[2];
    uint32_t diag_vgap[2];     /* 缺口触发 PLI 的次数（诊断限频） */

    /*  AI 注入预锁存缓冲（见文件头 MB_INJ_* 注释）。
     *  inj_q 懒分配：只有真正发生「未 latch 注入」的呼叫才占 ~60KB。
     *  inj_lock 只在缓冲/冲刷时短暂持有，不影响热路径转发。 */
    uint8_t  *inj_q;                        /* MB_INJ_SLOTS × MB_INJ_SLOT_MAX */
    uint16_t  inj_q_len[MB_INJ_SLOTS];      /* 每槽明文 RTP 帧长（0=空槽） */
    uint8_t   inj_q_side[MB_INJ_SLOTS];     /* 每槽目标 side */
    uint16_t  inj_q_hop;                    /* 写头 */
    uint16_t  inj_q_top;                    /* 读头 */
    uint32_t  inj_q_drop;                   /* 队列满丢弃帧数 */
    uint32_t  inj_q_flushed;                /* 已按节拍补发的累计帧数（排空时清零并打日志） */
    uint64_t  inj_q_first_ms;               /* 首帧入队时刻（0=队列空） */
    int       inj_q_giveup;                 /* 超时放弃缓冲（之后走盲发） */
    pthread_mutex_t inj_lock;
    /* #1/#2/#4 生命周期引用计数（__atomic_* 访问）：初始 1 为生命周期引用，
     * 仅当 reactor slot 摘除（或从未 arm）后才释放；临时引用由外部发送路径持有。
     * refs 归零时经 mb__relay_free_final 真正释放资源与结构体。 */
    int refs;
    int in_cb;          /* relay_cb 在途计数（owner 线程增减） */
    int stopping;       /* rtp_relay_stop 幂等入口 guard（CAS 0→1） */
    int stop_pending;   /* 重入 stop：生命周期引用延后到 relay_cb 退出再 drop */
    cnode_t *retire_node; /* bridge_release_call 交由 relay 收尾的 cnode（已摘 shard 链） */
    /* #2 出向 SRTP protect 串行化（send_ctx 被媒体线程与注入线程共享；临界区内不 I/O） */
    pthread_mutex_t srtp_tx_lock[2];
    uint32_t diag_srtp_prot_fail[2];
    uint32_t diag_xcode_fail[2];
    uint32_t diag_sendto_fail[2];
};

void mb__relay_free_final(struct rtp_relay *r);

static inline void mb__relay_ref(struct rtp_relay *r)
{
    if (r) __atomic_add_fetch(&r->refs, 1, __ATOMIC_RELAXED);
}

static inline void mb__relay_unref(struct rtp_relay *r)
{
    if (!r) return;
    if (__atomic_sub_fetch(&r->refs, 1, __ATOMIC_ACQ_REL) == 0)
        mb__relay_free_final(r);
}

typedef struct {
    int        ok;
    int        port;
    int        pt;
    codec_id_t cid;
    char       enc[24];
    char       rate[12];
    char       fmtp[512];  /* H.265 sprop-* 可能较长 */
} sdp_vsel_t;

/* 内部通用小工具（单向共享，零反向依赖） */
static inline uint32_t mb__ptr_shard(const void *c)
{
    return ((uintptr_t)c >> 4) & (BR_SHARDS - 1);
}

static inline cnode_t *mb__entry_find(bridge_mgr_t *m, const void *c)
{
    br_shard_t *s = &m->sh[mb__ptr_shard(c)];
    for (cnode_t *p = s->head; p; p = p->next)
        if (p->call == c)
            return p;
    return NULL;
}

static inline codec_id_t mb__pt_to_codec(int pt)
{
    static const struct {
        int        pt;
        codec_id_t cid;
    } k_static_audio_pt[] = {
        { 0,  CODEC_PCMU },
        { 8,  CODEC_PCMA },
        { 9,  CODEC_G722 },
        { 13, CODEC_CN   },
        { 18, CODEC_G729 },
    };
    const codec_ops_t *ops = codec_find_by_pt_kind(pt, CODEC_KIND_AUDIO);
    if (ops) return ops->id;
    for (size_t i = 0; i < NSBC_ARRAY_SIZE(k_static_audio_pt); ++i) {
        if (k_static_audio_pt[i].pt == pt)
            return k_static_audio_pt[i].cid;
    }
    return CODEC_NONE;
}

/* ---------- bridge_sdp.c 导出给 media_bridge.c / bridge_diag.c 的内部原语 ---------- */
int     mb__sdp_fmtp_for_pt(const char *sdp, size_t len, int pt,
                            char *buf, size_t cap);
int     mb__is_webrtc_sdp(const char *sdp, size_t len);
void    mb__inject_peer_fp(dtls_server_t *ds, const char *sdp, size_t len);
int     mb__sdp_inject_per_section(const char *in, size_t inlen,
                                   char *out, size_t outsz,
                                   const char *inject, size_t inject_len,
                                   int skip_rejected);
int     mb__sdp_ensure_video_mline(char *buf, size_t cap, int *len,
                                   const char *proto_line);
int     mb__sdp_build_webrtc_answer(const char *in, size_t inlen,
                                    char *out, size_t outsz,
                                    const char *ice_extra, size_t ice_extra_len,
                                    const char *rejected_extra,
                                    size_t rejected_extra_len,
                                    int start_mid);
int     mb__sdp_ensure_rtcp_mux(char *buf, size_t cap, size_t len);
int     mb__sdp_truncate_mlines(char *sdp, size_t len, int max_m);
void    mb__tok_copy(char *dst, size_t cap, sip_tok_t t);
int     mb__sdp_video_select(const char *sdp, size_t len, sdp_vsel_t *out);
int     mb__sdp_xc_add_offer_audio(char *sdp, size_t *lenp, size_t cap);
/* BUNDLE 内 PT 去重（RFC 9143 §7）：把与前面 m= 段编码名冲突的动态 PT
 * 重新编号并同步改写 fmt-list / rtpmap / fmtp / rtcp-fb。
 * 无冲突返回 0（不触碰 out），有改写返回写出的新长度。 */
int     mb__sdp_xc_bundle_dedup_pt(const char *in, size_t inlen,
                                   char *out, size_t outsz);
size_t  mb__sdp_answer_fix_directions(char *ans, size_t len, size_t cap,
                                      const char *offer, size_t offer_len);
size_t  mb__sdp_answer_add_ssrc(char *ans, size_t len, size_t cap,
                                uint32_t ssrc);
/* 按媒体类型（"audio"/"video"）给 answer 段追加 a=ssrc 声明：
 * 会议引擎每腿自选出向 SSRC，WebRTC 端必须在 SDP 中看到该值。 */
size_t  mb__sdp_answer_add_media_ssrc(char *ans, size_t len, size_t cap,
                                      const char *media, uint32_t ssrc);
int     mb__sdp_xc_answer_for_a(char *ans, size_t *lenp, size_t cap,
                                const char *a_offer, size_t a_off_len,
                                int a_pt);
int     mb__sdp_extract_audio_codecs(const char *sdp, size_t len,
                                     uint8_t *out_pts, codec_id_t *out_cids,
                                     int out_cap);
int     mb__sdp_extract_video_codecs(const char *sdp, size_t len,
                                     uint8_t *out_pts, int out_cap);
uint8_t mb__find_dtmf_pt(const char *sdp, size_t len);

#endif /* NSBC_BRIDGE_INTERNAL_H */
