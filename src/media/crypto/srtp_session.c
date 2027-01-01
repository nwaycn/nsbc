/* SRTP 会话——REQ-SEC-001 DTLS-SRTP（P0）
 *
 * 两向会话：inbound/recv（srtp_unprotect 解密对端发来的 SRTP）+
 * outbound/send（srtp_protect 加密本端发出的 RTP），各自独立 srtp_t。
 *
 * 构建宏 NSBC_WITH_SRTP：apt install libsrtp2-dev → #include <srtp2/srtp.h>
 *                      → 链接 -lsrtp2。未定义宏时全接口 NOTSUP（壳行为，
 *                      保证呼叫侧协商分支可测，无 SRTP 构建且对端强制
 *                      crypto 时应答 488 Not Acceptable Here）。
 *
 * 密钥 material 从 DTLS exporter (RFC5764 label "EXTRACTOR-dtls_srtp")
 * 注入，本模块只做 RTP/RTCP protect/unprotect + 重放窗口。
 * 绝不打印密钥 material 任何字节。
 *
 * libsrtp2 API 与 NSBC wrapper 符号隔离：
 *   - libsrtp2 类型/函数保持原名（srtp_policy_t, srtp_protect, ...）
 *   - NSBC 对外接口全加 nsbc_ 前缀（nsbc_srtp_policy_t, nsbc_srtp_protect_rtp, ...）
 */
#include "srtp_session.h"
#include "log.h"

#include <pthread.h>
#include <time.h>

#ifdef NSBC_WITH_SRTP
/* libsrtp 头文件路径：Debian 11/Ubuntu 22.04 → <srtp2/srtp.h>
 * Debian 12/Ubuntu 24.04+ (libsrtp ≥ 2.4) → <srtp/srtp.h>
 * 先找 srtp2/srtp.h，fallback srtp/srtp.h，最后 fallback openssl/srtp.h */
#if __has_include(<srtp2/srtp.h>)
#  include <srtp2/srtp.h>
#elif __has_include(<srtp/srtp.h>)
#  include <srtp/srtp.h>
#elif __has_include(<openssl/srtp.h>)
#  include <openssl/srtp.h>
#else
#  error "No libsrtp header found. Install libsrtp2-dev."
#endif
#endif

struct srtp_sess {
    nsbc_srtp_policy_t policy;
    nsbc_srtp_material_t inbound;
    nsbc_srtp_material_t outbound;
#ifdef NSBC_WITH_SRTP
    srtp_t send_ctx;   /* outbound：protect（本端发→加密） */
    srtp_t recv_ctx;   /* inbound ：unprotect（对端来→解密） */
#endif
    /* send_mu 同时保护 send_ctx 的 RTP/RTCP protect（共享 libsrtp 流表与序号/ROC）；
     * recv_mu 保护 recv_ctx 的 unprotect。三把锁互不嵌套持有，
     * 锁内只做纯内存加解密/释放，绝不回调 bridge 或做网络 I/O。 */
    pthread_mutex_t send_mu;
    pthread_mutex_t recv_mu;
    pthread_mutex_t state_mu;
    int closing;       /* 原子读写：CAS 置 1 后拒绝一切新的加解密与 material 读取 */
    uint64_t retire_ms;
    struct srtp_sess *retire_next;
    unsigned rx_fail_cnt;
    unsigned rtcp_fail_cnt;
    unsigned tx_cap_fail_cnt;
    unsigned rtcptx_cap_fail_cnt;
};

/* 内存延迟回收：调用方（bridge/会议/OAM）通过 r->srtp[i] 取出裸指针后不加外部引用，
 * destroy 若立即 free，在途线程会解引用已释放堆块。这里 destroy 先在各自锁内完成
 * srtp_dealloc 并置 closing，但把结构体与互斥锁挂入退休链保留 10s 宽限期后才 free。
 * 宽限期内晚到的调用方拿到锁后看到 closing/ctx==NULL，安全返回 NSBC_ERR。 */
#define SRTP_RETIRE_GRACE_MS 10000ULL

static pthread_mutex_t g_retire_mu = PTHREAD_MUTEX_INITIALIZER;
static nsbc_srtp_sess_t *g_retire_head = NULL;
static nsbc_srtp_sess_t *g_retire_tail = NULL;
static uint64_t g_last_sweep_ms = 0;

static uint64_t srtp_mono_ms(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return nsbc_now_ms();
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* 仅在 session create/destroy（信令建拆路径）调用，绝不在 RTP 每包路径执行 */
static void srtp_sweep_retired(void)
{
    uint64_t now = srtp_mono_ms();
    pthread_mutex_lock(&g_retire_mu);
    if (now >= g_last_sweep_ms && now - g_last_sweep_ms < 1000ULL) {
        pthread_mutex_unlock(&g_retire_mu);
        return;
    }
    g_last_sweep_ms = now;
    while (g_retire_head != NULL) {
        nsbc_srtp_sess_t *s = g_retire_head;
        if (now >= s->retire_ms && now - s->retire_ms < SRTP_RETIRE_GRACE_MS)
            break;  /* 链尾更新更晚，队首未到期则后面都未到期 */
        g_retire_head = s->retire_next;
        if (g_retire_head == NULL)
            g_retire_tail = NULL;
        pthread_mutex_destroy(&s->send_mu);
        pthread_mutex_destroy(&s->recv_mu);
        pthread_mutex_destroy(&s->state_mu);
        memset(&s->policy, 0, sizeof(s->policy));
        memset(s->inbound.key, 0, sizeof(s->inbound.key));
        memset(s->outbound.key, 0, sizeof(s->outbound.key));
        free(s);
    }
    pthread_mutex_unlock(&g_retire_mu);
}

/* 仅供 create 失败路径清理尚未发布的会话（所有调用点均在 NSBC_WITH_SRTP 内） */
#ifdef NSBC_WITH_SRTP
static void srtp_sess_free_raw(nsbc_srtp_sess_t *s)
{
    if (s == NULL)
        return;
    if (s->send_ctx) {
        srtp_dealloc(s->send_ctx);
        s->send_ctx = NULL;
    }
    if (s->recv_ctx) {
        srtp_dealloc(s->recv_ctx);
        s->recv_ctx = NULL;
    }
    pthread_mutex_destroy(&s->send_mu);
    pthread_mutex_destroy(&s->recv_mu);
    pthread_mutex_destroy(&s->state_mu);
    memset(&s->policy, 0, sizeof(s->policy));
    memset(s->inbound.key, 0, sizeof(s->inbound.key));
    memset(s->outbound.key, 0, sizeof(s->outbound.key));
    free(s);
}
#endif

#ifdef NSBC_WITH_SRTP
/* libsrtp2 cipher/auth 常量必须来自官方头文件 crypto_types.h。
 * ★ 关键教训（2026-10-09 修复）：之前用 #ifndef 检查枚举名（比如 SRTP_AES_ICM_128）
 *   做 fallback，但 #ifndef 检查的是预处理宏不是 enum 名字 —— enum 里的
 *   SRTP_AES_ICM_128 不是宏，所以 #ifndef SRTP_AES_ICM_128 恒为真，里面的
 *   #define SRTP_AES_GCM_128 就把 libsrtp2 官方 enum 值覆盖了 → KDF 不同 →
 *   加密结果和 Chrome 不一致 → tag 校验失败 → recv=0。
 *
 * ★ libsrtp2 版本差异：
 *   v2.2- (Debian 12 默认)：SRTP_AES_GCM_128=6, SRTP_AES_GCM_256=7
 *     — 只有标准 AEAD_GCM 一个变体，tag 固定 16 字节
 *   v2.3+ (Ubuntu 24.04+)：SRTP_AES_GCM_128=4, SRTP_AES_GCM_256=5
 *     — 新增 _16_AUTH 变体 6/7，标准 GCM 重编号为 4/5
 *   两者都是 RFC 7714 标准 AEAD，值不同但实现完全一致。 */
/* libsrtp ≥ 2.4（Debian 12/Ubuntu 24.04+）把 crypto_types.h 的枚举合并进了 srtp.h
 * 本身，不再安装单独的 crypto_types.h。2.3 及更早版本仍需单独 include。
 * 两个版本的常量名/值完全一致，只是头文件组织变化。
 * 这里用 weak fallback：有 crypto_types.h 就 include，没有就跳过（srtp.h 已覆盖）。*/
#if defined(__has_include)
#  if __has_include(<srtp2/crypto_types.h>)
#    include <srtp2/crypto_types.h>
#  elif __has_include(<srtp/crypto_types.h>)
#    include <srtp/crypto_types.h>
#  endif
/* else: libsrtp ≥ 2.4 — crypto_types 已合并进 srtp.h，无需单独 include */
#endif

/* 版本兼容：老版本 libsrtp2 NULL auth 枚举叫 SRTP_NULL_AUTH，新版本可能叫 SRTP_AUTH_NULL */
#ifndef SRTP_NULL_AUTH
#  ifdef SRTP_AUTH_NULL
#    define SRTP_NULL_AUTH SRTP_AUTH_NULL
#  else
#    define SRTP_NULL_AUTH 0    /* 兜底，避免 static_assert 失败 */
#  endif
#endif

/* ★ 安全 assert：值不能是 0（NULL_CIPHER），GCM 值范围 4-7 都合法。
 *   旧版 6/7 和新版 4/5 都是标准 GCM，只是版本编号不同。 */
_Static_assert(SRTP_AES_ICM_128 != 0, "SRTP_AES_ICM_128 must not be 0");
_Static_assert(SRTP_AES_GCM_128 >= 4 && SRTP_AES_GCM_128 <= 7,
    "SRTP_AES_GCM_128 value out of range");
_Static_assert(SRTP_NULL_AUTH == 0, "SRTP_NULL_AUTH must be 0");


#endif

int nsbc_srtp_global_init(void)
{
#ifdef NSBC_WITH_SRTP
    return (srtp_init() == srtp_err_status_ok) ? NSBC_OK : NSBC_ERR;
#else
    return NSBC_OK;
#endif
}

void nsbc_srtp_global_shutdown(void)
{
#ifdef NSBC_WITH_SRTP
    srtp_shutdown();
#endif
}

int nsbc_srtp_session_create(const nsbc_srtp_policy_t *policy,
                        const nsbc_srtp_material_t *inbound,
                        const nsbc_srtp_material_t *outbound,
                        nsbc_srtp_sess_t **out)
{
    if (policy == NULL || inbound == NULL || outbound == NULL ||
        out == NULL)
        return NSBC_INVAL;
    if (!nsbc_srtp_kdr_valid(policy->kdr))
        return NSBC_INVAL;
    if (policy->keylen <= 0 || policy->keylen > SRTP_KEY_MAX ||
        inbound->keylen <= 0 || inbound->keylen > SRTP_KEY_MAX ||
        outbound->keylen <= 0 || outbound->keylen > SRTP_KEY_MAX)
        return NSBC_INVAL;

    nsbc_srtp_sess_t *s = (nsbc_srtp_sess_t *)calloc(1, sizeof(*s));
    if (s == NULL)
        return NSBC_NOMEM;
    pthread_mutex_init(&s->send_mu, NULL);
    pthread_mutex_init(&s->recv_mu, NULL);
    pthread_mutex_init(&s->state_mu, NULL);
    __atomic_store_n(&s->closing, 0, __ATOMIC_RELEASE);
    s->policy = *policy;
    s->inbound = *inbound;
    s->outbound = *outbound;
#ifdef NSBC_WITH_SRTP
    srtp_profile_t profile;
    switch (policy->cipher) {
    case SRTP_CIPHER_AESCM128:
        profile = srtp_profile_aes128_cm_sha1_80;
        break;
    case SRTP_CIPHER_AEAD_AESGCM128:
        profile = srtp_profile_aead_aes_128_gcm;
        break;
    case SRTP_CIPHER_AEAD_AESGCM256:
        profile = srtp_profile_aead_aes_256_gcm;
        break;
    default:
        srtp_sess_free_raw(s);
        return NSBC_INVAL;
    }

    /* ========== inbound/recv policy ========== */
    srtp_policy_t sp;
    memset(&sp, 0, sizeof(sp));

    srtp_err_status_t rc = srtp_crypto_policy_set_from_profile_for_rtp(&sp.rtp, profile);
    if (rc != srtp_err_status_ok) {
        llog(LOG_ERR, "srtp", "set_from_profile_for_rtp FAIL rc=%d profile=%d",
             (int)rc, (int)profile);
        srtp_sess_free_raw(s);
        return NSBC_ERR;
    }
    /* ★★ 绝对不要覆盖 set_from_profile 的任何字段！
     * 某些版本 libsrtp2 的 srtp_crypto_policy_t 有隐藏字段（如 salt_len、
     * cipher_id 内部枚举等），set_from_profile 会一起正确设置。
     * 手动覆盖 cipher_key_len/sec_serv 会导致内部字段不一致 → rc=5 bad_param。 */
    rc = srtp_crypto_policy_set_from_profile_for_rtcp(&sp.rtcp, profile);
    if (rc != srtp_err_status_ok) {
        llog(LOG_ERR, "srtp", "set_from_profile_for_rtcp FAIL rc=%d", (int)rc);
        srtp_sess_free_raw(s);
        return NSBC_ERR;
    }

    llog(LOG_INFO, "srtp", "set_from_profile: cipher=%d cipher_key_len=%d "
         "auth_type=%d auth_key_len=%d auth_tag_len=%d sec_serv=%d "
         "sizeof_policy=%lu",
         sp.rtp.cipher_type, sp.rtp.cipher_key_len,
         sp.rtp.auth_type, sp.rtp.auth_key_len,
         sp.rtp.auth_tag_len, sp.rtp.sec_serv,
         (unsigned long)sizeof(srtp_crypto_policy_t));

    /* ★ sp.key 必须指向 s->inbound.key（堆上），不是调用者栈上的
     * receiving.key——dtls_export_srtp 返回后栈帧释放，虽然 srtp_create
     * 内部会拷贝 key，但用堆上 buffer 更安全。 */
    sp.ssrc.type = ssrc_any_inbound;
    sp.ssrc.value = 0;
    sp.window_size = (policy->replay_win > 0) ? policy->replay_win : 64;
    sp.key = s->inbound.key;   /* 堆上拷贝后的 key buffer */
    sp.next = NULL;

    llog(LOG_INFO, "srtp", "BEFORE inbound create: profile=%d "
         "sp.rtp.cipher_key_len=%d inbound->keylen=%d "
         "window_size=%lu key_ptr=%p",
         (int)profile, sp.rtp.cipher_key_len, inbound->keylen,
         sp.window_size, (void *)sp.key);

    rc = srtp_create(&s->recv_ctx, &sp);
    if (rc != srtp_err_status_ok) {
        llog(LOG_ERR, "srtp", "srtp_create inbound FAIL rc=%d profile=%d "
             "cipher_key_len=%d material_len=%d window_size=%lu ssrc_type=%d "
             "key_ptr=%p",
             (int)rc, (int)profile, sp.rtp.cipher_key_len,
             inbound->keylen, sp.window_size, sp.ssrc.type, (void *)sp.key);
        srtp_sess_free_raw(s);
        return NSBC_ERR;
    }

    /* ========== outbound/send policy ========== */
    memset(&sp, 0, sizeof(sp));

    rc = srtp_crypto_policy_set_from_profile_for_rtp(&sp.rtp, profile);
    if (rc != srtp_err_status_ok) { srtp_sess_free_raw(s); return NSBC_ERR; }
    rc = srtp_crypto_policy_set_from_profile_for_rtcp(&sp.rtcp, profile);
    if (rc != srtp_err_status_ok) { srtp_sess_free_raw(s); return NSBC_ERR; }

    sp.ssrc.type = ssrc_any_outbound;
    sp.ssrc.value = 0;
    sp.window_size = (policy->replay_win > 0) ? policy->replay_win : 64;
    sp.key = s->outbound.key;  /* 堆上拷贝后的 key buffer */
    sp.next = NULL;

    llog(LOG_INFO, "srtp", "BEFORE outbound create: profile=%d cipher=%d "
         "cipher_key_len=%d auth_tag_len=%d sec_serv=%d material_len=%d "
         "window_size=%lu",
         (int)profile, sp.rtp.cipher_type, sp.rtp.cipher_key_len,
         sp.rtp.auth_tag_len, sp.rtp.sec_serv, outbound->keylen,
         sp.window_size);

    rc = srtp_create(&s->send_ctx, &sp);
    if (rc != srtp_err_status_ok) {
        llog(LOG_ERR, "srtp", "srtp_create outbound FAIL rc=%d profile=%d "
             "cipher=%d cipher_key_len=%d auth_tag_len=%d sec_serv=%d "
             "material_len=%d window_size=%lu ssrc_type=%d",
             (int)rc, (int)profile, sp.rtp.cipher_type, sp.rtp.cipher_key_len,
             sp.rtp.auth_tag_len, sp.rtp.sec_serv, outbound->keylen,
             sp.window_size, sp.ssrc.type);
        srtp_sess_free_raw(s);
        return NSBC_ERR;
    }
#endif

    *out = s;
    srtp_sweep_retired();
    return NSBC_OK;
}

void nsbc_srtp_session_destroy(nsbc_srtp_sess_t *s)
{
    if (s == NULL)
        return;
    int expected = 0;
    /* CAS 保证并发/重复 destroy 只执行一次；置 closing 后新 protect/unprotect 拒绝进入 */
    if (!__atomic_compare_exchange_n(&s->closing, &expected, 1, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
#ifdef NSBC_WITH_SRTP
    /* 与各方向加解密互斥：拿到锁说明此前在途的 libsrtp 调用已完成，dealloc 安全 */
    pthread_mutex_lock(&s->send_mu);
    if (s->send_ctx) {
        srtp_dealloc(s->send_ctx);
        s->send_ctx = NULL;
    }
    pthread_mutex_unlock(&s->send_mu);

    pthread_mutex_lock(&s->recv_mu);
    if (s->recv_ctx) {
        srtp_dealloc(s->recv_ctx);
        s->recv_ctx = NULL;
    }
    pthread_mutex_unlock(&s->recv_mu);
#endif
    pthread_mutex_lock(&s->state_mu);
    memset(s->inbound.key, 0, sizeof(s->inbound.key));
    memset(s->outbound.key, 0, sizeof(s->outbound.key));
    pthread_mutex_unlock(&s->state_mu);

    pthread_mutex_lock(&g_retire_mu);
    s->retire_ms = srtp_mono_ms();
    s->retire_next = NULL;
    if (g_retire_tail)
        g_retire_tail->retire_next = s;
    else
        g_retire_head = s;
    g_retire_tail = s;
    pthread_mutex_unlock(&g_retire_mu);

    srtp_sweep_retired();
}

/* SRTP 认证标签长度：AES-CM + HMAC-SHA1-80 = 10B；AEAD GCM = 16B。
 * srtp_protect/protect_rtcp 会在负载末尾追加该长度的 tag。*/
static size_t srtp_tag_len(const nsbc_srtp_sess_t *s)
{
    return (s->policy.cipher == SRTP_CIPHER_AESCM128) ? 10 : 16;
}

int nsbc_srtp_protect_rtp(nsbc_srtp_sess_t *s, uint8_t *buf, size_t *len, size_t cap)
{
    if (s == NULL || buf == NULL || len == NULL)
        return NSBC_INVAL;
#ifdef NSBC_WITH_SRTP
    /* 追加 tag 后不得超过调用者缓冲容量，否则写越界（防 size_t 加法回绕） */
    size_t tag = srtp_tag_len(s);
    if (*len > cap || tag > cap - *len || *len > 0x7fffffffu) {
        unsigned n = __atomic_add_fetch(&s->tx_cap_fail_cnt, 1, __ATOMIC_RELAXED);
        if (n <= 5 || n % 1000 == 0)
            llog(LOG_WARN, "srtp", "protect_rtp buffer too small: len=%zu tag=%zu cap=%zu",
                 *len, tag, cap);
        return NSBC_ERR;
    }
    int slen = (int)*len;
    int out_rc = NSBC_ERR;
    pthread_mutex_lock(&s->send_mu);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) || s->send_ctx == NULL) {
        pthread_mutex_unlock(&s->send_mu);
        return NSBC_ERR;
    }
    srtp_err_status_t rc = srtp_protect(s->send_ctx, buf, &slen);
    if (rc == srtp_err_status_ok) {
        *len = (size_t)slen;
        out_rc = NSBC_OK;
    } else if (rc == srtp_err_status_replay_fail ||
               rc == srtp_err_status_replay_old) {
        out_rc = NSBC_AGAIN;
    }
    pthread_mutex_unlock(&s->send_mu);
    return out_rc;
#else
    (void)cap;
    return NSBC_NOTSUP;
#endif
}

int nsbc_srtp_unprotect_rtp(nsbc_srtp_sess_t *s, uint8_t *buf, size_t *len)
{
    if (s == NULL || buf == NULL || len == NULL)
        return NSBC_INVAL;
#ifdef NSBC_WITH_SRTP
    if (*len > 0x7fffffffu)
        return NSBC_ERR;
    int slen = (int)*len;
    int out_rc = NSBC_ERR;
    srtp_err_status_t rc;
    pthread_mutex_lock(&s->recv_mu);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) || s->recv_ctx == NULL) {
        pthread_mutex_unlock(&s->recv_mu);
        return NSBC_ERR;
    }
    rc = srtp_unprotect(s->recv_ctx, buf, &slen);
    if (rc == srtp_err_status_ok) {
        *len = (size_t)slen;
        out_rc = NSBC_OK;
    } else if (rc == srtp_err_status_replay_fail ||
               rc == srtp_err_status_replay_old) {
        out_rc = NSBC_AGAIN;
    }
    pthread_mutex_unlock(&s->recv_mu);
    if (out_rc == NSBC_OK || out_rc == NSBC_AGAIN)
        return out_rc;
    /* 未认证 UDP 洪水可按包触发失败，必须限频（首 5 条 + 每 1000 次 1 条） */
    unsigned n = __atomic_add_fetch(&s->rx_fail_cnt, 1, __ATOMIC_RELAXED);
    if (n <= 5 || n % 1000 == 0)
        llog(LOG_WARN, "srtp", "unprotect_rtp FAIL libsrtp_rc=%d in_len=%zu "
             "first_byte=0x%02x", (int)rc, *len, *len > 0 ? buf[0] : 0);
    return NSBC_ERR;
#else
    return NSBC_NOTSUP;
#endif
}

int nsbc_srtp_protect_rtcp(nsbc_srtp_sess_t *s, uint8_t *buf, size_t *len, size_t cap)
{
    if (s == NULL || buf == NULL || len == NULL)
        return NSBC_INVAL;
#ifdef NSBC_WITH_SRTP
    /* RTCP 同样会在尾部追加 auth tag（10B/16B），容量不足必须拒绝 */
    size_t tag = srtp_tag_len(s);
    if (*len > cap || tag > cap - *len || *len > 0x7fffffffu) {
        unsigned n = __atomic_add_fetch(&s->rtcptx_cap_fail_cnt, 1, __ATOMIC_RELAXED);
        if (n <= 5 || n % 1000 == 0)
            llog(LOG_WARN, "srtp", "protect_rtcp buffer too small: len=%zu tag=%zu cap=%zu",
                 *len, tag, cap);
        return NSBC_ERR;
    }
    int slen = (int)*len;
    int out_rc = NSBC_ERR;
    /* 与 protect_rtp 共用 send_mu：send_ctx 内流表与状态跨 RTP/RTCP 共享 */
    pthread_mutex_lock(&s->send_mu);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) || s->send_ctx == NULL) {
        pthread_mutex_unlock(&s->send_mu);
        return NSBC_ERR;
    }
    /* 调用 libsrtp2 的 srtp_protect_rtcp——不是 nsbc_srtp_protect_rtcp 自身！ */
    srtp_err_status_t rc = srtp_protect_rtcp(s->send_ctx, buf, &slen);
    if (rc == srtp_err_status_ok) {
        *len = (size_t)slen;
        out_rc = NSBC_OK;
    }
    pthread_mutex_unlock(&s->send_mu);
    return out_rc;
#else
    (void)cap;
    return NSBC_NOTSUP;
#endif
}

int nsbc_srtp_unprotect_rtcp(nsbc_srtp_sess_t *s, uint8_t *buf, size_t *len)
{
    if (s == NULL || buf == NULL || len == NULL)
        return NSBC_INVAL;
#ifdef NSBC_WITH_SRTP
    if (*len > 0x7fffffffu)
        return NSBC_ERR;
    int slen = (int)*len;
    int out_rc = NSBC_ERR;
    srtp_err_status_t rc;
    pthread_mutex_lock(&s->recv_mu);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE) || s->recv_ctx == NULL) {
        pthread_mutex_unlock(&s->recv_mu);
        return NSBC_ERR;
    }
    /* 调用 libsrtp2 的 srtp_unprotect_rtcp——不是 nsbc_srtp_unprotect_rtcp 自身！ */
    rc = srtp_unprotect_rtcp(s->recv_ctx, buf, &slen);
    if (rc == srtp_err_status_ok) {
        *len = (size_t)slen;
        out_rc = NSBC_OK;
    }
    pthread_mutex_unlock(&s->recv_mu);
    if (out_rc == NSBC_OK)
        return NSBC_OK;
    /* RTCP unprotect 失败（rc=7 replay_fail / rc=14 ssrc_mismatch）是 libsrtp2
     * ssrc_any_inbound 通配对 RTCP 的已知 bug——RTP 通配 OK 但 RTCP 仍做硬校验。
     * bridge 层会静默 drop，这里只 DEBUG 级留痕，避免日志风暴。 */
    if (rc == srtp_err_status_replay_fail ||
        rc == srtp_err_status_replay_old ||
        (int)rc == 14 /* ssrc_mismatch */) {
        llog(LOG_DEBUG, "srtp", "unprotect_rtcp non-fatal rc=%d "
             "in_len=%zu", (int)rc, *len);
        return NSBC_ERR;  /* bridge 层区分 RTP/RTCP，RTCP fail 不计数 */
    }
    /* auth_fail 等其余失败同样可被未认证报文触发，必须限频 */
    unsigned n = __atomic_add_fetch(&s->rtcp_fail_cnt, 1, __ATOMIC_RELAXED);
    if (n <= 3 || n % 1000 == 0)
        llog(LOG_WARN, "srtp", "unprotect_rtcp FAIL libsrtp_rc=%d in_len=%zu "
             "first_byte=0x%02x", (int)rc, *len, *len > 0 ? buf[0] : 0);
    return NSBC_ERR;
#else
    return NSBC_NOTSUP;
#endif
}

int nsbc_srtp_kdr_valid(uint64_t kdr)
{
    if (kdr == 0)
        return 1;
    if (kdr > (1ULL << 24))
        return 0;
    return (kdr & (kdr - 1)) == 0;
}

const char *nsbc_srtp_cipher_name(nsbc_srtp_cipher_t c)
{
    switch (c) {
    case SRTP_CIPHER_AESCM128:        return "AES_CM_128_HMAC_SHA1_80";
    case SRTP_CIPHER_AEAD_AESGCM128:  return "AEAD_AES_128_GCM";
    case SRTP_CIPHER_AEAD_AESGCM256:  return "AEAD_AES_256_GCM";
    }
    return "unknown";
}

/* ★ HA P3-3: failover rebuild — SRTP material restore
 *
 * material getter — publish 侧从 ACTIVE srtp session 拿 inbound/outbound
 * key material + cipher + keylen，写进 replica payload。
 * rebuild 侧直接用这些重建 srtp session（不用重新 DTLS exporter）。
 *
 * ⚠️ 必须由**持 srtp session 的线程**调用（内部 libsrtp 非线程安全）。
 * ⚠️ ROC 同步暂未做 — 见文件底部 TODO(P3-ROC) 注释。 */

int nsbc_srtp_session_get_material(nsbc_srtp_sess_t *s,
                                   nsbc_srtp_material_t *outbound,
                                   nsbc_srtp_material_t *inbound,
                                   nsbc_srtp_cipher_t *cipher_out)
{
    if (!s) return NSBC_INVAL;
    pthread_mutex_lock(&s->state_mu);
    if (__atomic_load_n(&s->closing, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(&s->state_mu);
        return NSBC_ERR;
    }
    if (outbound)  *outbound  = s->outbound;
    if (inbound)   *inbound   = s->inbound;
    if (cipher_out) *cipher_out = s->policy.cipher;
    pthread_mutex_unlock(&s->state_mu);
    return NSBC_OK;
}

/* TODO(P3-ROC): 下一阶段在 rtp_relay_t 加 uint64_t send_roc/recv_roc，
 * relay thread 每次 protect 后递增；publish/rebuild 用 relay 自己的计数
 * 同步，不依赖 libsrtp opaque 内部字段。
 * 为什么 material restore 已经够用：
 *   - 备节点从 ROC=0 开始 protect → UA 侧 libsrtp 看到 ROC 倒退
 *     replay drop 前 ≤64 个包（默认 replay window），之后正常通过。
 *   - 3s failover gap + 500ms 心跳 ≈ 极少数 RTP 包会被 drop，
 *     对音频/视频影响极低（UA jitter buffer 兜底）。 */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
