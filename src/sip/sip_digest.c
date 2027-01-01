#include "sip_digest.h"
#include "md5.h"
#include "nsbc_id.h"
#include "log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <pthread.h>

/* nonce 明文结构：<expiry_ms-hex16>.<rand16hex>
 * 签名：md5(expiry "." rand "." secret) 取前 16 hex
 * 完整 nonce：<exp>.<rand>.<sig16>，共 16+1+16+1+16=50 字符 */

/* ★ 返回 int：NSBC_OK / NSBC_NOMEM（strdup 失败）
 * 旧签名 void digest_init 未检查 strdup 返回值，后续 snprintf("%s", NULL) 是 UB */
int digest_init(digest_cfg_t *d, const char *realm, const char *secret,
                uint64_t ttl_ms, digest_ha1_fn cb, void *ud)
{
    if (!d) return NSBC_INVAL;
    /* strdup：cfg_get_str 返回的指针可能被后续 yaml 覆盖，
     * realm 来自 signaling 模块的固定缓冲区也一起 strdup 保证安全。
     * strdup 失败 → 置 NULL，后续 snprintf("%s", NULL) 在标准下是 UB，
     * 所以这里直接返回错误让调用方处理（通常是放弃 digest auth）。 */
    if (realm) {
        d->realm = (const char *)strdup(realm);
        if (!d->realm) goto nomem;
    } else {
        d->realm = NULL;
    }
    if (secret && secret[0]) {
        d->server_secret = (const char *)strdup(secret);
        if (!d->server_secret) goto nomem_secret;
    } else {
        /* 安全修复（P1-4）：禁止回退硬编码弱密钥 "nsbc"，自动生成进程级 64 hex 随机密钥 */
        char rand_sec[65];
        if (nsbc_rand_token(rand_sec, sizeof(rand_sec), 64) != NSBC_OK)
            goto nomem_secret;
        d->server_secret = (const char *)strdup(rand_sec);
        if (!d->server_secret) goto nomem_secret;
        llog(LOG_WARN, "dig", "digest_init: empty server_secret, generated ephemeral random secret");
    }
    d->nonce_ttl_ms = ttl_ms ? ttl_ms : 300000;
    d->ha1_cb = cb;
    d->ha1_ud = ud;
    return NSBC_OK;
nomem_secret:
    free((void *)d->realm); d->realm = NULL;
nomem:
    d->realm = NULL; d->server_secret = NULL;
    llog(LOG_ERR, "dig", "digest_init strdup failed");
    return NSBC_NOMEM;
}

void digest_free(digest_cfg_t *d)
{
    if (!d) return;
    free((void *)d->realm); d->realm = NULL;
    free((void *)d->server_secret); d->server_secret = NULL;
}

/* ★ nonce 长度组成（用宏替代硬编码 50）：
 *   exp 16 hex + '.' + rand 16 hex + '.' + sig 16 hex = 50 字符 */
#define DIGEST_NONCE_EXP_HEX   16
#define DIGEST_NONCE_RAND_HEX  16
#define DIGEST_NONCE_SIG_HEX   16
#define DIGEST_NONCE_LEN       (DIGEST_NONCE_EXP_HEX + 1 + DIGEST_NONCE_RAND_HEX + 1 + DIGEST_NONCE_SIG_HEX)

static int ct_memeq(const char *a, const char *b, size_t n)
{
    unsigned char diff = 0;
    for (size_t i = 0; i < n; ++i)
        diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

/* ★ P2-12：response 摘要常量时间比较（兼容 hex 大小写）。
 * 长度差异本身公开（MD5 hex 固定 32 字符），长度不等直接判失败；
 * 等长先转小写到栈上缓冲，再用已有 ct_memeq 逐字节 XOR 累加，
 * 消除 strcasecmp 遇到首个不同字符即提前返回的时序侧信道。 */
static int digest_resp_eq_ct(const char *expect, const char *resp)
{
    char lresp[65];
    size_t elen = strlen(expect);
    size_t rlen = strlen(resp);
    if (elen != rlen || rlen == 0 || rlen >= sizeof(lresp))
        return 0;
    for (size_t i = 0; i < rlen; ++i) {
        char ch = resp[i];
        lresp[i] = (ch >= 'A' && ch <= 'Z') ? (char)(ch + ('a' - 'A')) : ch;
    }
    lresp[rlen] = '\0';
    return ct_memeq(expect, lresp, elen);
}

/* ★ P1-13 / P2-12 摘要：按 (nonce, cnonce) 维度记录单调递增的 nc 防重放窗口。
 * 固定大小静态表（16 分片 × 512 槽 = 8192 条），每分片独立互斥锁，运行时零 malloc。
 * 每槽约 152B，8192 槽约 1.25MB BSS 静态内存，REGISTER 高频验证只承担微秒级锁内比较。
 * 严格约束：本表只在密码摘要 HMAC 验证通过之后读写，伪造包绝不能推进 last_nc。 */
#define DIGEST_NC_SHARDS        16
#define DIGEST_NC_SLOTS         512   /* 2 的幂，方便位掩码取模 */
#define DIGEST_NC_PROBE_MAX     16    /* 分片内线性探测上限（固定 O(1) 最坏开销） */
#define DIGEST_CNONCE_MAX       64    /* cnonce 最大允许字节数（防异常超长输入） */

typedef struct {
    char     nonce[SIP_NONCE_LEN];            /* 64B；digest_make_nonce 固定 50 字符 */
    char     cnonce[DIGEST_CNONCE_MAX + 1];   /* 65B，含 NUL */
    uint64_t last_nc;                        /* 已接受的 (nonce,cnonce) 最大 nc 值 */
    uint64_t last_seen_ms;                   /* 最近一次更新时间（诊断/观测用） */
    int      used;                           /* 只从 0→1，绝不回清 0（保证开放寻址无空洞） */
} digest_nc_slot_t;

typedef struct {
    pthread_mutex_t lock;
    digest_nc_slot_t slots[DIGEST_NC_SLOTS];
    unsigned next_evict;                     /* 保留字段：满簇已改为窗口内 LRU 替换，不再使用 */
} digest_nc_shard_t;

#define DIGEST_NC_SHARD_INIT { .lock = PTHREAD_MUTEX_INITIALIZER }
static digest_nc_shard_t g_nc_shards[DIGEST_NC_SHARDS] = {
    DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT,
    DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT,
    DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT,
    DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT, DIGEST_NC_SHARD_INIT
};

/* FNV-1a 32 位哈希：混入 nonce 与 cnonce（加分隔符避免拼接歧义） */
static uint32_t digest_nc_hash(const char *nonce, const char *cnonce)
{
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)nonce; *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    h ^= 0xffu;
    h *= 16777619u;
    for (const unsigned char *p = (const unsigned char *)cnonce; *p; ++p) {
        h ^= *p;
        h *= 16777619u;
    }
    return h;
}

/* 摘要密码校验已通过后才调用：原子地检查并推进 (nonce, cnonce) 的 last_nc。
 * 返回 1 = nc 严格递增（或首见）已记录，放行；返回 0 = 重放/乱序旧 nc，拒绝。
 * 锁内只做定长字符串比较与拷贝，不跨任何 I/O；调用方此时仍未持有其他锁。 */
static int digest_nc_replay_check(const char *nonce, const char *cnonce,
                                  uint64_t nc_val, uint64_t now_ms)
{
    size_t nlen = strlen(nonce);
    size_t clen = strlen(cnonce);
    if (nlen == 0 || nlen >= SIP_NONCE_LEN ||
        clen == 0 || clen > DIGEST_CNONCE_MAX)
        return 0;

    uint32_t h = digest_nc_hash(nonce, cnonce);
    unsigned shard_idx = h & (DIGEST_NC_SHARDS - 1);
    /* 槽起始下标取哈希高段位移位后的位，避免与分片低 4 位强相关导致聚集 */
    unsigned base_slot = (h >> 4) & (DIGEST_NC_SLOTS - 1);
    digest_nc_shard_t *sh = &g_nc_shards[shard_idx];

    int found = 0;
    int free_idx = -1;
    pthread_mutex_lock(&sh->lock);
    for (unsigned i = 0; i < DIGEST_NC_PROBE_MAX; ++i) {
        unsigned idx = (base_slot + i) & (DIGEST_NC_SLOTS - 1);
        digest_nc_slot_t *sl = &sh->slots[idx];
        if (!sl->used) {
            /* used 只增不减、从不产生空洞，遇空槽即可确认键不在表中 */
            free_idx = (int)idx;
            break;
        }
        if (strcmp(sl->nonce, nonce) == 0 && strcmp(sl->cnonce, cnonce) == 0) {
            found = 1;
            free_idx = (int)idx;
            break;
        }
    }

    if (found) {
        digest_nc_slot_t *sl = &sh->slots[free_idx];
        if (nc_val <= sl->last_nc) {
            /* 已有记录且 nc 未严格大于 last_nc → 重放或迟到旧包，保持 last_nc 不变 */
            pthread_mutex_unlock(&sh->lock);
            return 0;
        }
        sl->last_nc = nc_val;
        sl->last_seen_ms = now_ms;
        pthread_mutex_unlock(&sh->lock);
        return 1;
    }

    /* 表中无记录：优先写探测路径上的空槽；若 16 个连续槽全满，则仅在探测窗口内
     * 选 last_seen_ms 最小（最久未使用）的槽原地覆盖。
     * 保证新键落在 [base_slot, base_slot+15] 窗口内、下次线性探测必可达，
     * 且不覆盖窗口外其它哈希簇的键；used 始终保持 1，不产生空洞。 */
    unsigned slot_idx;
    if (free_idx >= 0) {
        slot_idx = (unsigned)free_idx;
    } else {
        unsigned best_i = 0;
        uint64_t oldest_ms = sh->slots[base_slot].last_seen_ms;
        for (unsigned i = 1; i < DIGEST_NC_PROBE_MAX; ++i) {
            unsigned idx = (base_slot + i) & (DIGEST_NC_SLOTS - 1);
            if (sh->slots[idx].last_seen_ms < oldest_ms) {
                oldest_ms = sh->slots[idx].last_seen_ms;
                best_i = i;
            }
        }
        slot_idx = (base_slot + best_i) & (DIGEST_NC_SLOTS - 1);
    }
    digest_nc_slot_t *sl = &sh->slots[slot_idx];
    memcpy(sl->nonce, nonce, nlen);
    sl->nonce[nlen] = '\0';
    memcpy(sl->cnonce, cnonce, clen);
    sl->cnonce[clen] = '\0';
    sl->last_nc = nc_val;
    sl->last_seen_ms = now_ms;
    sl->used = 1;
    pthread_mutex_unlock(&sh->lock);
    return 1;
}

int digest_make_nonce(const digest_cfg_t *d, uint64_t now_ms, char *out,
                      size_t outsz)
{
    if (!d || !d->server_secret || !d->server_secret[0])
        return NSBC_ERR;
    char randhex[DIGEST_NONCE_RAND_HEX + 1];
    if (nsbc_rand_token(randhex, sizeof(randhex), DIGEST_NONCE_RAND_HEX) != NSBC_OK)
        return NSBC_ERR;
    uint64_t exp = now_ms + d->nonce_ttl_ms;
    char base[80], sig33[SIP_RESP_LEN];
    {
        int nb = snprintf(base, sizeof(base),
                          "%0*llx.%s",
                          DIGEST_NONCE_EXP_HEX, (unsigned long long)exp, randhex);
        if (nb < 0 || (size_t)nb >= sizeof(base)) return NSBC_NOSPC;
    }
    /* digest_init 保证 server_secret 非空，不再存在硬编码 "nsbc" 回退 */
    nsbc_md5_hex_n(sig33, 3, base, ".", d->server_secret);
    int n = snprintf(out, outsz, "%s.%.*s", base, DIGEST_NONCE_SIG_HEX, sig33);
    return (n > 0 && (size_t)n < outsz) ? NSBC_OK : NSBC_NOSPC;
}

int digest_check_nonce(const digest_cfg_t *d, const char *nonce, size_t nlen,
                       uint64_t now_ms)
{
    if (!d || !d->server_secret || !d->server_secret[0])
        return NSBC_AUTH;
    /* ★ 用宏替代硬编码 nlen != 50 */
    if (nlen != DIGEST_NONCE_LEN ||
        nonce[DIGEST_NONCE_EXP_HEX] != '.' ||
        nonce[DIGEST_NONCE_EXP_HEX + 1 + DIGEST_NONCE_RAND_HEX] != '.')
        return NSBC_AUTH;
    char base[40];
    memcpy(base, nonce, DIGEST_NONCE_EXP_HEX + 1 + DIGEST_NONCE_RAND_HEX);
    base[DIGEST_NONCE_EXP_HEX + 1 + DIGEST_NONCE_RAND_HEX] = '\0';
    char expect33[SIP_RESP_LEN];
    /* digest_init 保证 server_secret 非空，且使用常量时间比较防时序侧信道 */
    nsbc_md5_hex_n(expect33, 3, base, ".", d->server_secret);
    if (!ct_memeq(expect33,
                  nonce + DIGEST_NONCE_EXP_HEX + 1 + DIGEST_NONCE_RAND_HEX + 1,
                  DIGEST_NONCE_SIG_HEX))
        return NSBC_AUTH;
    char ex[DIGEST_NONCE_EXP_HEX + 1];
    memcpy(ex, nonce, DIGEST_NONCE_EXP_HEX);
    ex[DIGEST_NONCE_EXP_HEX] = '\0';
    uint64_t exp = (uint64_t)strtoull(ex, NULL, 16);
    return now_ms <= exp ? NSBC_OK : NSBC_EXPIRED;
}

int digest_make_challenge(const digest_cfg_t *d, int stale, char *out,
                          size_t outsz)
{
    char nonce[SIP_NONCE_LEN];
    /* 质询生成处用墙钟单调时间均可；签名只与内容相关，时效判定由
     * 调用方传 now_ms，这里用 0 基准由校验方解释绝对毫秒。 */
    if (digest_make_nonce(d, nsbc_now_ms(), nonce, sizeof(nonce)) != NSBC_OK)
        return NSBC_ERR;
    int n = snprintf(
        out, outsz,
        /* RFC 3261 §22.2 ABNF: algorithm = "algorithm" EQUAL ("MD5" / token)
         * ABNF 里的引号是字面值标记，实际输出不带引号：algorithm=MD5 */
        "Digest realm=\"%s\", nonce=\"%s\", algorithm=MD5, qop=\"auth\"%s",
        d->realm, nonce, stale ? ", stale=true" : "");
    llog(LOG_DEBUG, "dig", "challenge: len=%d nonce_len=%zu realm=%s",
         n, strlen(nonce), d->realm);
    return (n > 0 && (size_t)n < outsz) ? NSBC_OK : NSBC_NOSPC;
}

static void tok_copy(char *dst, size_t dstsz, sip_tok_t t)
{
    size_t n = t.len < dstsz - 1 ? t.len : dstsz - 1;
    memcpy(dst, t.p, n);
    dst[n] = '\0';
}

dig_auth_rc_t digest_verify(const digest_cfg_t *d, const sip_msg_t *m,
                            const sip_auth_t *a, uint64_t now_ms)
{
    if (!a || a->scheme.len == 0)
        return DIG_AUTH_BAD_FORMAT;
    char scheme[16];
    tok_copy(scheme, sizeof(scheme), a->scheme);
    if (strcasecmp(scheme, "Digest"))
        return DIG_AUTH_NOTSUP;

    char user[128], realm[128], nonce[80], uri[256], qop[16], nc[16],
        cnonce[128], resp[40], algo[16];
    user[0] = realm[0] = nonce[0] = uri[0] = qop[0] = nc[0] = cnonce[0] =
        resp[0] = algo[0] = '\0';
    for (int i = 0; i < a->nparams; ++i) {
        const sip_param_t *p = &a->params[i];
        char name[32];
        tok_copy(name, sizeof(name), p->name);
        char *dst = NULL;
        size_t cap = 0;
        if (!strcasecmp(name, "username")) { dst = user; cap = sizeof(user); }
        else if (!strcasecmp(name, "realm")) { dst = realm; cap = sizeof(realm); }
        else if (!strcasecmp(name, "nonce")) { dst = nonce; cap = sizeof(nonce); }
        else if (!strcasecmp(name, "uri")) { dst = uri; cap = sizeof(uri); }
        else if (!strcasecmp(name, "qop")) { dst = qop; cap = sizeof(qop); }
        else if (!strcasecmp(name, "nc")) { dst = nc; cap = sizeof(nc); }
        else if (!strcasecmp(name, "cnonce")) { dst = cnonce; cap = sizeof(cnonce); }
        else if (!strcasecmp(name, "response")) { dst = resp; cap = sizeof(resp); }
        else if (!strcasecmp(name, "algorithm")) { dst = algo; cap = sizeof(algo); }
        if (dst && p->val.p)
            tok_copy(dst, cap, p->val);
    }
    if (algo[0] && strcasecmp(algo, "MD5"))
        return DIG_AUTH_NOTSUP;
    if (!user[0] || !realm[0] || !nonce[0] || !uri[0] || !resp[0])
        return DIG_AUTH_BAD_FORMAT;

    /* ★ P1 RFC 3261 §22.2 / RFC 2617：realm 必须等于本域，uri 必须等于请求行
     * 的 Request-URI。否则客户端可对任意 uri 计算 HA2 通过认证，实际请求却
     * 指向别处（认证语义绕过）。 */
    if (strcmp(realm, d->realm) != 0 ||
        m->ruri_raw.p == NULL || strlen(uri) != m->ruri_raw.len ||
        memcmp(uri, m->ruri_raw.p, m->ruri_raw.len) != 0) {
        llog(LOG_WARN, "dig",
             "key=bad_digest reason=uri_realm_mismatch user=%s realm=%s uri=%s",
             user, realm, uri);
        return DIG_AUTH_MISMATCH;
    }

    int nrc = digest_check_nonce(d, nonce, strlen(nonce), now_ms);
    if (nrc == NSBC_AUTH)
        return DIG_AUTH_BAD_NONCE;
    if (nrc == NSBC_EXPIRED)
        return DIG_AUTH_STALE_NONCE;

    const char *ha1 = d->ha1_cb
        ? d->ha1_cb(realm, strlen(realm), user, strlen(user), d->ha1_ud)
        : NULL;
    /* ⚠️ 移除 static ha1_fallback（多 worker 并发写竞态，P0 线程安全 Bug）。
     * 生产环境必须通过 ha1_cb 提供每个用户的 HA1；没有 ha1_cb 且无匹配用户 → 拒绝认证。 */
    if (!ha1) {
        llog(LOG_WARN, "dig",
             "key=fail2ban reason=user_unknown user=%s realm=%s",
             user, realm);
        return DIG_AUTH_USER_UNKNOWN;
    }

    char method[16];
    size_t ml = m->method_str.len < sizeof(method) - 1
        ? m->method_str.len : sizeof(method) - 1;
    memcpy(method, m->method_str.p, ml);
    method[ml] = '\0';

    char ha2[33];
    nsbc_md5_hex_n(ha2, 3, method, ":", uri);
    llog(LOG_DEBUG, "dig", "verify: user=%s realm=%s qop=%s nc=%s cnonce=%s",
         user, realm, qop[0]?qop:"(none)", nc[0]?nc:"(none)", cnonce[0]?cnonce:"(none)");
    /* ★ HA1 脱敏：等价于明文密码的 MD5，生产环境即使 DEBUG 也不能全量打印 */
    char ha1_mask[8] = {0};
    if (ha1) snprintf(ha1_mask, sizeof(ha1_mask), "%.4s***", ha1);
    llog(LOG_DEBUG, "dig", "verify: ha1=%s ha2=%s client_resp=%s",
         ha1_mask, ha2, resp);
    char expect[33];
    uint64_t nc_val = 0;
    if (qop[0]) {
        if (strcasecmp(qop, "auth") || !nc[0] || !cnonce[0])
            return DIG_AUTH_BAD_FORMAT;
        /* ★ RFC 2617 nc 严格格式校验（8LHEX，兼容 1~8 位 hex 写法）：
         * 逐字符限定 0-9a-fA-F，拒绝前导空白/'+'/'-'/'0x'，长度限定 1~8；
         * cnonce 非空且长度上限 64 字节，防异常超长输入。 */
        size_t nclen = strlen(nc);
        if (nclen < 1 || nclen > 8 ||
            strlen(cnonce) == 0 || strlen(cnonce) > DIGEST_CNONCE_MAX)
            return DIG_AUTH_BAD_FORMAT;
        for (size_t i = 0; i < nclen; ++i) {
            char ch = nc[i];
            if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                  (ch >= 'A' && ch <= 'F')))
                return DIG_AUTH_BAD_FORMAT;
        }
        char *nc_end = NULL;
        unsigned long long ncv = strtoull(nc, &nc_end, 16);
        if (!nc_end || *nc_end != '\0' || ncv == 0)
            return DIG_AUTH_BAD_FORMAT;
        nc_val = (uint64_t)ncv;
        /* H(HA1:nonce:nc:cnonce:qop:HA2) —— 摘要仍用客户端原始 nc 字符串计算 */
        nsbc_md5_t c;
        nsbc_md5_init(&c);
        char sep = ':';
        const char *parts[6] = {ha1, nonce, nc, cnonce, qop, ha2};
        for (int i = 0; i < 6; ++i) {
            if (i)
                nsbc_md5_update(&c, &sep, 1);
            nsbc_md5_update(&c, parts[i], strlen(parts[i]));
        }
        uint8_t dg[16];
        nsbc_md5_final(&c, dg);
        static const char hx[] = "0123456789abcdef";
        for (int i = 0; i < 16; ++i) {
            expect[i * 2] = hx[dg[i] >> 4];
            expect[i * 2 + 1] = hx[dg[i] & 15];
        }
        expect[32] = '\0';
    } else {
        /* 兼容无 qop 旧终端：H(HA1:nonce:HA2)
         * 注：RFC 2069 无 nc 字段，无法用 nc 做防重放窗口；为兼容老设备保持原兼容逻辑，
         * 防重放依赖 nonce 时效（ttl）与 nonce 随机签名。 */
        nsbc_md5_hex_n(expect, 5, ha1, ":", nonce, ":", ha2);
    }
    /* ★ P2-12：常量时间比较摘要；P1-13：只有摘要匹配通过后才有权推进 last_nc */
    int digest_match = digest_resp_eq_ct(expect, resp);
    llog(LOG_DEBUG, "dig", "verify: server_expect=%s match=%d", expect, digest_match);
    if (!digest_match)
        return DIG_AUTH_MISMATCH;

    if (qop[0]) {
        if (!digest_nc_replay_check(nonce, cnonce, nc_val, now_ms)) {
            /* ★ 重放/乱序旧 nc 返回 DIG_AUTH_STALE_NONCE（而非 MISMATCH）：
             * 已读 registrar.c:1150 确认：STALE_NONCE 分支回 401 + stale=true + 新 nonce，
             * 且不调用 b2b_guard_notify(AUTH_FAIL)、不计 fail2ban；客户端按 RFC 2617 收到
             * stale=true 后用新 nonce + nc=00000001 自动重试即可自愈。
             * 反之若返回 MISMATCH，registrar 会回 403 并上报 b2b_guard_notify(AUTH_FAIL)，
             * 正常用户遭遇乱序/重传或被恶意重放时反而会被累计封禁 IP，且 403 无法自动换新 nonce。 */
            llog(LOG_WARN, "dig",
                 "key=digest_replay user=%s nc=%s cnonce=%s reason=nc_not_increasing",
                 user, nc, cnonce);
            return DIG_AUTH_STALE_NONCE;
        }
    }
    return DIG_AUTH_OK;
}

void digest_make_ha1(const char *user, const char *realm, const char *pass,
                     char out33[SIP_RESP_LEN])
{
    /* H(user:realm:pass)：通过逐段喂入插入冒号 */
    nsbc_md5_t c;
    nsbc_md5_init(&c);
    char sep = ':';
    nsbc_md5_update(&c, user, strlen(user));
    nsbc_md5_update(&c, &sep, 1);
    nsbc_md5_update(&c, realm, strlen(realm));
    nsbc_md5_update(&c, &sep, 1);
    nsbc_md5_update(&c, pass, strlen(pass));
    uint8_t dg[16];
    nsbc_md5_final(&c, dg);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        out33[i * 2] = hx[dg[i] >> 4];
        out33[i * 2 + 1] = hx[dg[i] & 15];
    }
    out33[32] = '\0';
}

int digest_client_response(const char *user, const char *realm,
                           const char *pass, const char *method,
                           const char *uri, const char *nonce,
                           const char *nc, const char *cnonce,
                           char resp33[SIP_RESP_LEN])
{
    char ha1[33];
    digest_make_ha1(user, realm, pass, ha1);
    return digest_client_response_ha1(ha1, method, uri, nonce, nc, cnonce,
                                      "auth", resp33);
}

/* ---------- UAC 侧：parse challenge + build Authorization ---------- */

/* 找 hdr 中 key=value 对。value 可有引号。返回值：找到返回 1，dst 为值；
 * 找不到返回 0。outsz 不够返回 -1。
 * ★ 边界检查：key 前面必须是字符串起始、逗号、空格或 \t，
 *   避免 xrealm= / notrealm= 这类前缀匹配。 */
static int find_quoted_param(const char *hdr, size_t hlen,
                             const char *key, char *dst, size_t dstsz)
{
    char needle[64];
    int n = snprintf(needle, sizeof(needle), "%s=", key);
    if (n < 0 || (size_t)n >= sizeof(needle)) return 0;
    const char *p = memmem(hdr, hlen, needle, (size_t)n);
    if (!p) return 0;
    /* token 边界：p 之前必须是分隔符或字符串起始 */
    if (p > hdr) {
        char prev = p[-1];
        if (prev != ',' && prev != ' ' && prev != '\t') {
            /* 不是 token 边界，跳过这次匹配 */
            return 0;
        }
    }
    p += n;
    size_t remaining = hlen - (size_t)(p - hdr);
    if (*p == '"') {
        ++p; --remaining;
        const char *end = p;
        while (*end && remaining > 0 && *end != '"') { ++end; --remaining; }
        size_t vlen = (size_t)(end - p);
        if (vlen >= dstsz) return -1;
        memcpy(dst, p, vlen);
        dst[vlen] = '\0';
        return 1;
    } else {
        /* 无引号：逗号或字符串结尾 */
        const char *end = p;
        while (*end && *end != ',' && *end != ' ' && *end != '\t') ++end;
        size_t vlen = (size_t)(end - p);
        if (vlen >= dstsz) return -1;
        memcpy(dst, p, vlen);
        dst[vlen] = '\0';
        return 1;
    }
}

static int find_flag_param(const char *hdr, size_t hlen,
                           const char *key, int *out)
{
    char needle[64];
    int n = snprintf(needle, sizeof(needle), "%s=true", key);
    if (n < 0 || (size_t)n >= sizeof(needle)) return 0;
    /* ★ 边界检查 + 用 memmem */
    const char *p = memmem(hdr, hlen, needle, (size_t)n);
    if (!p) { *out = 0; return 0; }
    if (p > hdr) {
        char prev = p[-1];
        if (prev != ',' && prev != ' ' && prev != '\t') {
            *out = 0; return 0;
        }
    }
    *out = 1; return 1;
}

int digest_parse_challenge(const char *hdr_value, digest_challenge_t *out)
{
    if (!hdr_value || !out) return NSBC_INVAL;
    memset(out, 0, sizeof(*out));

    /* 跳过 scheme："Digest realm=..." 或 "Digest"（可能大小写混合） */
    const char *s = hdr_value;
    while (*s == ' ' || *s == '\t') ++s;
    if (strncasecmp(s, "Digest", 6) != 0) {
        /* 可能是 Proxy-Authenticate 用了其他 scheme */
        return NSBC_NOTSUP;
    }
    s += 6;
    if (*s == ':') ++s;
    while (*s == ' ' || *s == '\t') ++s;

    size_t hlen = strlen(s);
    int found = 0;

    if (find_quoted_param(s, hlen, "realm", out->realm, sizeof(out->realm)) > 0) ++found;
    find_quoted_param(s, hlen, "nonce", out->nonce, sizeof(out->nonce));
    find_quoted_param(s, hlen, "opaque", out->opaque, sizeof(out->opaque));
    find_quoted_param(s, hlen, "qop", out->qop, sizeof(out->qop));
    find_quoted_param(s, hlen, "algorithm", out->algorithm, sizeof(out->algorithm));
    find_flag_param(s, hlen, "stale", &out->stale);

    if (!found || !out->nonce[0]) {
        /* realm 或 nonce 缺失 → 格式无效 */
        return NSBC_INVAL;
    }
    /* qop 若是 auth,auth-int 列表仅支持 RFC 2617 的 auth（auth-int 需 hash body）。
     * 修复原“找不到 auth 退选第一个 token（如 auth-int）”导致摘要必错、对端反复
     * 401/407 的挑战循环：只接受完整 auth token，否则明确返回 NSBC_NOTSUP 交
     * 调用方走指数退避，绝不生成非 auth 的 qop 参数。 */
    if (out->qop[0]) {
        char list[64];
        int nl = snprintf(list, sizeof(list), "%s", out->qop);
        int found_auth = 0;
        if (nl >= 0 && (size_t)nl < sizeof(list)) {
            const char *p = list;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == ',') ++p;
                const char *ks = p;
                while (*p && *p != ',') ++p;
                const char *ke = p;
                while (ke > ks && (ke[-1] == ' ' || ke[-1] == '\t')) --ke;
                if ((size_t)(ke - ks) == 4 && strncasecmp(ks, "auth", 4) == 0) {
                    found_auth = 1;
                    break;
                }
            }
        }
        if (!found_auth)
            return NSBC_NOTSUP;
        memcpy(out->qop, "auth", 5);
    }
    if (!out->algorithm[0]) {
        strncpy(out->algorithm, "MD5", sizeof(out->algorithm) - 1);
        out->algorithm[sizeof(out->algorithm) - 1] = '\0';
    } else if (strcasecmp(out->algorithm, "MD5") != 0) {
        /* MD5-sess / SHA-256 等暂不支持 */
        return NSBC_NOTSUP;
    }
    return NSBC_OK;
}

int digest_client_response_ha1(const char *ha132,
                               const char *method, const char *uri,
                               const char *nonce,
                               const char *nc, const char *cnonce,
                               const char *qop,
                               char resp33[SIP_RESP_LEN])
{
    if (!ha132 || !method || !uri || !nonce || !cnonce || !resp33)
        return NSBC_INVAL;

    /* HA2 = H(method:uri) */
    char ha2[33];
    nsbc_md5_hex_n(ha2, 3, method, ":", uri);

    nsbc_md5_t c;
    nsbc_md5_init(&c);
    char sep = ':';
    const char *parts[6] = {ha132, nonce};
    int nparts = 2;
    if (qop && qop[0]) {
        if (!nc || !*nc) return NSBC_INVAL;
        parts[nparts++] = nc;
        parts[nparts++] = cnonce;
        parts[nparts++] = qop;
    }
    parts[nparts++] = ha2;

    for (int i = 0; i < nparts; ++i) {
        if (i) nsbc_md5_update(&c, &sep, 1);
        nsbc_md5_update(&c, parts[i], strlen(parts[i]));
    }
    uint8_t dg[16];
    nsbc_md5_final(&c, dg);
    static const char hx[] = "0123456789abcdef";
    for (int i = 0; i < 16; ++i) {
        resp33[i * 2] = hx[dg[i] >> 4];
        resp33[i * 2 + 1] = hx[dg[i] & 15];
    }
    resp33[32] = '\0';
    return NSBC_OK;
}

int digest_client_build_auth(const char *username, const char *realm,
                             const char *nonce, const char *opaque,
                             const char *qop,
                             const char *nc, const char *cnonce,
                             const char *method, const char *uri,
                             const char *ha1_or_pass, int is_ha1,
                             char *out, size_t outsz)
{
    if (!username || !realm || !nonce || !method || !uri
        || !ha1_or_pass || !out || outsz == 0) return NSBC_INVAL;

    char ha1[33];
    if (is_ha1) {
        if (strlen(ha1_or_pass) != 32) return NSBC_INVAL;
        memcpy(ha1, ha1_or_pass, 32);
        ha1[32] = '\0';
    } else {
        digest_make_ha1(username, realm, ha1_or_pass, ha1);
    }

    char resp33[SIP_RESP_LEN];
    int rc = digest_client_response_ha1(ha1, method, uri, nonce,
                                         nc, cnonce, qop, resp33);
    if (rc != NSBC_OK) return rc;

    /* Authorization: Digest username="u", realm="r", nonce="n", uri="u",
     *   [qop=auth,] nc=00000001, cnonce="c", response="resp",
     *   algorithm=MD5[, opaque="o"]
     * 返回值：成功 NSBC_OK，截断 NSBC_NOSPC。snprintf 返回的是字符数，不能当 rc */
    int n;
    if (qop && qop[0]) {
        if (opaque && opaque[0]) {
            n = snprintf(out, outsz,
                "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                "uri=\"%s\", qop=%s, nc=%s, cnonce=\"%s\", response=\"%s\", "
                "algorithm=MD5, opaque=\"%s\"",
                username, realm, nonce, uri, qop, nc, cnonce, resp33, opaque);
        } else {
            n = snprintf(out, outsz,
                "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                "uri=\"%s\", qop=%s, nc=%s, cnonce=\"%s\", response=\"%s\", "
                "algorithm=MD5",
                username, realm, nonce, uri, qop, nc, cnonce, resp33);
        }
    } else {
        if (opaque && opaque[0]) {
            n = snprintf(out, outsz,
                "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                "uri=\"%s\", response=\"%s\", algorithm=MD5, opaque=\"%s\"",
                username, realm, nonce, uri, resp33, opaque);
        } else {
            n = snprintf(out, outsz,
                "Digest username=\"%s\", realm=\"%s\", nonce=\"%s\", "
                "uri=\"%s\", response=\"%s\", algorithm=MD5",
                username, realm, nonce, uri, resp33);
        }
    }
    if (n < 0 || (size_t)n >= outsz) return NSBC_NOSPC;
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
