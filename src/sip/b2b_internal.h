#ifndef NSBC_B2B_INTERNAL_H
#define NSBC_B2B_INTERNAL_H

/* B2BUA 模块内部共享声明（仅限 src/sip/b2b*.c 之间使用，不对外暴露至 src/include/）。
 *
 * 约定：
 *   - 公共类型（b2b_leg_t / b2b_call_t / b2b_cfg_t）仍在 src/include/b2bua.h 定义；
 *   - 本文件仅承载私有结构体 struct b2b_core 与跨文件内部函数（b2b__* 前缀）。
 */

#include "b2bua.h"
#include "ha.h"
#include "srtp_session.h"
#include <pthread.h>

#define B2B_CALL_SHARDS         1024
#define B2B_WS_GRACE_MS         8000u
#define B2B_PERKEY_N            4096
#define HA_REPL_DIALOG_BUF_MAX  256
#define B2B_CALL_MAGIC          0xB2B0C411u

/* reactor 线程内本地接收端口传递（定义在 sip_transport.c） */
extern __thread uint16_t g_rx_local_port;
extern __thread sip_tr_proto_t g_rx_proto;

typedef struct {
    b2b_sdp_hook_fn fn;
    void *ud;
} b2b_sdp_hook_slot_t;

/* RFC 3264 SDP 媒体方向（b2b_ctrl.c 实现，b2bua.c re-INVITE 复用） */
typedef enum {
    SDP_DIR_NONE = 0,
    SDP_DIR_SENDRECV,
    SDP_DIR_SENDONLY,
    SDP_DIR_RECVONLY,
    SDP_DIR_INACTIVE
} sdp_dir_t;

typedef struct {
    pthread_mutex_t lock;
    call_link_t *head;
} call_shard_t;

struct b2b_core {
    b2b_cfg_t cfg;
    mem_slab_t *slab;
    call_shard_t sh[B2B_CALL_SHARDS];
    uint64_t active, total, failed;
    uint32_t atomic_concurrent; /* 原子计数：全局同时在处理的呼叫数（并发硬限制） */
    uint32_t dump_gen;          /* 枚举代数：每次 list 自增，配合 dump_mark 去重 */
    volatile int stopping;      /* 停机标志（b2b_core_destroy 置位） */
    int own_sig_arena;          /* 1=cfg.sig_arena 由 b2b_core_create 自建，destroy 时回收 */
    struct {
        pthread_mutex_t lock;
        uint32_t count;
        char key[128];
    } pk[B2B_PERKEY_N];

    /* HA P1: STANDBY 对话锚点环形缓冲 */
    pthread_mutex_t ha_dlg_lock;
    uint64_t        ha_dlg_head;
    repl_rec_t      ha_dlg_buf[HA_REPL_DIALOG_BUF_MAX];
};

/* ---------- b2b_hooks.c 内部调度原语 ---------- */
void b2b__run_end_hooks(b2b_call_t *c, int a_final);
int  b2b__sdp_hook_count(b2b_sdp_hook_kind_t kind);
int  b2b__sdp_hooks_snapshot(b2b_sdp_hook_kind_t kind,
                             b2b_sdp_hook_slot_t *out, int cap);
int  b2b__reg_hook_count(void);
int  b2b__run_reg_hooks(sip_tr_proto_t proto, const nsbc_sa_t *peer,
                        sip_msg_t *m, sip_txn_t *t);
int  b2b__resp_hook_count(void);
void b2b__run_resp_hooks(const char *callid, int status, const char *www_val);
int  b2b__cdr_hook_count(void);
void b2b__run_cdr_hooks(const cdr_event_t *ev);
int  b2b__media_view_hook_count(void);
int  b2b__run_media_view_hooks(b2b_call_t *c, int leg, b2b_media_view_t *mv);

/* ---------- b2b_diag.c 内部辅助 ---------- */
int  b2b__buf_put(char *out, size_t cap, size_t *pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));

/* ---------- b2b_ha.c 内部回调与复制载荷布局 ---------- */
typedef struct {
    uint8_t  action;
    uint8_t  media_done;
    uint8_t  hangup_by;
    uint8_t  hold_legs;
    char callid_a[80];
    char callid_b[80];
    char loc_tag_a[32];
    char rem_tag_a[32];
    char loc_tag_b[32];
    char rem_tag_b[32];
    char aor[256];
    char prof_name[128];
    char orig_to[128];
    char clip[48];
    char dst_number[48];
    uint32_t cseq_a;
    uint32_t cseq_b;
    uint64_t start_ms;
    uint8_t  leg0_state;
    uint8_t  leg1_state;
    uint8_t  a_final;
    uint16_t a_rtp, a_rtcp;
    uint16_t b_rtp, b_rtcp;
    uint8_t  relay_latched_a;
    uint8_t  relay_latched_b;
    uint8_t  relay_mode;
    char peer_a_ip[INET6_ADDRSTRLEN];
    char peer_b_ip[INET6_ADDRSTRLEN];
    uint16_t peer_a_port;
    uint16_t peer_b_port;
    uint8_t  codec_pt_a;
    uint8_t  codec_pt_b;
    uint16_t codec_cr_a;
    uint16_t codec_cr_b;
    uint32_t ssrc_a;
    uint32_t ssrc_b;
    uint32_t ssrc_in_a;
    uint32_t ssrc_in_b;
    uint8_t  srtp_cipher_a;
    uint8_t  srtp_keylen_a;
    uint8_t  srtp_out_a[SRTP_KEY_MAX];
    uint8_t  srtp_in_a[SRTP_KEY_MAX];
    uint8_t  srtp_cipher_b;
    uint8_t  srtp_keylen_b;
    uint8_t  srtp_out_b[SRTP_KEY_MAX];
    uint8_t  srtp_in_b[SRTP_KEY_MAX];
    uint64_t srtp_roc_send_a;
    uint64_t srtp_roc_recv_a;
    uint64_t srtp_roc_send_b;
    uint64_t srtp_roc_recv_b;
    /* 呼叫建立至今的已流逝毫秒数（同机单调时钟差），备端重建换算本地单调 start_ms */
    uint64_t elapsed_ms;
} b2b_repl_dlg_confirm_t;

int  b2b__repl_apply(void *ud, const repl_rec_t *rec);
void b2b__repl_on_role_switch(void *ud, ha_role_t role);

/* ---------- b2b_xfer.c 内部接口 ---------- */
int  b2b__send_refer_notify(b2b_call_t *c, int refer_leg,
                            int sipfrag_status, const char *subscription_state);
int  b2b__xfer_invite_c(b2b_call_t *c);
void b2b__xfer_ack(b2b_call_t *c, int non2xx);
void b2b__xfer_adopt(b2b_call_t *c);
void b2b__xfer_fail(b2b_call_t *c, int status, const char *substate);
int  b2b__attended_transfer(b2b_call_t *c, int ua_leg);

/* ---------- b2b_ctrl.c 内部接口 ---------- */
void      b2b__call_aor_of(const b2b_call_t *c, int li, char *out, size_t outsz);
void      b2b__disarm_ws_lost_timer(b2b_call_t *c);
int       b2b__em_pick_play_pt(const char *sdp);
int       b2b__em_pick_ring_pt(const char *sdp);
int       b2b__em_sdp_audio_single_pt(const char *in, int in_len, char *out,
                                      size_t outsz, int pt);
void      b2b__early_media_start(b2b_call_t *c);
sdp_dir_t b2b__sdp_get_direction(const char *sdp, size_t len);
int       b2b__sdp_set_direction(char *buf, size_t *len, size_t cap, sdp_dir_t d);
sdp_dir_t b2b__sdp_answer_dir(sdp_dir_t offer);

/* ---------- b2bua.c 提供给拆分子模块的内部原语 ---------- */
void        b2b__add_atomic(uint64_t *p, int64_t v);
int         b2b__concurrent_try_inc(b2b_core_t *co);
void        b2b__concurrent_dec(b2b_core_t *co);
/* per-key 并发槽（originate 路径也需检查目标分机是否已在通话，
 * 避免向已忙分机发新 INVITE 打断现有通话） */
int         b2b__perkey_try_inc(b2b_core_t *co, const char *key);
void        b2b__perkey_dec(b2b_core_t *co, const char *key);
size_t      b2b__nat_sdp_rewrite(char *sdp, size_t sdp_len, size_t cap,
                                 const char *new_rtp_ip, const char *new_sip_ip);
int         b2b__arm_noanswer_timer(b2b_call_t *c);
int         b2b__respond_txn(b2b_core_t *co, sip_txn_t *t, int status,
                             const char *contact, const char *extra,
                             const char *body, size_t bodylen);
void        b2b__respond_a(b2b_call_t *c, int status, const char *body,
                           size_t bodylen);
int         b2b__send_preanswer_183(b2b_call_t *c);
void        b2b__send_cancel_req(b2b_call_t *c, int leg);
void        b2b__start_b_leg(b2b_call_t *c, sip_txn_t *t, nsbc_sa_t bd,
                             const char *nruri, const char *bto);
void        b2b__strip_tag_str(char *dst, size_t cap, const char *src);
void        b2b__tbl_link(b2b_core_t *co, b2b_call_t *c, int leg);
b2b_call_t *b2b__tbl_find(b2b_core_t *co, const char *callid, size_t len,
                          int *leg_out);
b2b_call_t *b2b__tbl_find_ref(b2b_core_t *co, const char *callid, size_t len,
                              int *leg_out);
void        b2b__leg_txn_store(sip_txn_t **slot, sip_txn_t *t);
void        b2b__call_put(b2b_call_t *c);
void        b2b__call_destroy(b2b_call_t *c);
void        b2b__new_branch(char *out, size_t outsz);
int         b2b__build_dlg_req(b2b_core_t *co, b2b_leg_t *l,
                               sip_method_t method, long cseq,
                               const char *ruri, const char *to_with_tag,
                               const char *branch, const char *extra,
                               const char *body, size_t bodylen,
                               const char *content_type,
                               char *out, size_t outsz);
sip_txn_t  *b2b__send_invite_b(b2b_call_t *c, int leg_idx,
                               const char *body, size_t bodylen, int reinv,
                               const char *extra);
void        b2b__maybe_restart_media(b2b_call_t *c,
                                     const char *sdp0, size_t len0,
                                     const char *sdp1, size_t len1);
void        b2b__cli_tu(sip_txn_t *t, const sip_msg_t *m, txn_event_t ev,
                        void *ud);
void        b2b__send_bye_leg(b2b_call_t *c, int leg);
/* originate 后置 app（&park/&hangup/&echo/&conference/&ai）事件驱动执行：
 * B 腿 200 OK 时（b2bua.c cli_tu，持 call 锁）只挂 post_app_node，
 * TimerThread 到期后调用本函数执行实际动作（内部自行加锁）。 */
void        b2b__originate_post_app(b2b_call_t *c);
void        b2b__originate_post_app_cb(uint64_t now_ms, void *arg);

#endif /* NSBC_B2B_INTERNAL_H */
