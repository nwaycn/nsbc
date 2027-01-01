/* 注册增强——粗骨架（REQ-REG-ENH，P1/P2）
 *
 * 安全备注（接线批必须处理，勿在评审中声称已安全）：
 *  - 当前 gruu_token 用 FNV-1a 占位，非密码学；生产必须换 HMAC（
 *    md5 头目前在 src/sip 私有目录，接线批将其提升为公共导出或经
 *    digest 模块挂回调）；temp-gruu 已改用 CSPRNG 随机 token + 映射表（非派生）；
 *  - 映射表/授权表为无锁定槽，仅单线程口径；接线批分片哈希 + RCU。
 */
#include "reg_enhance.h"
#include "nsbc_id.h"

#define GRUU_OPAQUE_MAX 24  /* base64url 截断长度 */

typedef struct {
    int  used;
    char aor[REGENH_AOR_MAX];
    char opaque[GRUU_OPAQUE_MAX + 1];
    gruu_kind_t kind;
    uint64_t salt_epoch_ms;
} gruu_rec_t;

typedef struct {
    int  used;
    char tenant[32];
    char subject[REGENH_USER_MAX]; /* 被授权主体：from 账号/网关账号 */
    char prefix[REGENH_PREFIX_MAX];
} grant_rec_t;

struct reg_enh {
    gruu_cfg_t cfg;
    gruu_rec_t gruu[REGENH_GRANT_CAP];
    int n_gruu;
    grant_rec_t grants[REGENH_GRANT_CAP];
    int n_grants;
    uint64_t pub_salt;   /* 随机实例盐，杜绝由 pub-GRUU 逆推堆槽地址 */
    reg_sync_ops_t sync;
};

/* FNV-1a 64（占位；见文件头安全备注） */
static uint64_t fnv1a(const char *s, uint64_t salt)
{
    uint64_t h = 1469598103934665603ULL ^ salt;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 1099511628211ULL;
    }
    return h;
}

static void b64url(uint64_t v, char *out, size_t cap)
{
    static const char a[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    size_t n = 0;
    while (v != 0 && n + 1 < cap) {
        out[n++] = a[v & 63u];
        v >>= 6;
    }
    if (n == 0 && cap > 1)
        out[n++] = a[0];
    out[n] = '\0';
}

int reg_enh_create(const gruu_cfg_t *cfg, reg_enh_t **out)
{
    reg_enh_t *e;
    if (out == NULL)
        return NSBC_INVAL;
    e = (reg_enh_t *)calloc(1, sizeof(*e));
    if (e == NULL)
        return NSBC_NOMEM;
    if (cfg != NULL)
        e->cfg = *cfg;
    if (nsbc_rand_fill(&e->pub_salt, sizeof(e->pub_salt)) != NSBC_OK || e->pub_salt == 0)
        e->pub_salt = (uint64_t)nsbc_now_ms() ^ 0x9E3779B97F4A7C15ULL;
    *out = e;
    return NSBC_OK;
}

void reg_enh_destroy(reg_enh_t *e)
{
    free(e);
}

int gruu_issue(reg_enh_t *e, const char *aor, gruu_kind_t kind,
               char *out, size_t cap)
{
    gruu_rec_t *slot = NULL;
    int stale_idx = -1;
    char tok[24];   /* nsbc_rand_token(hex_len=16) 输出 16 个 hex 字符 + NUL */
    size_t need;
    if (e == NULL || aor == NULL || out == NULL || cap < 8)
        return NSBC_INVAL;
    if (kind != GRUU_PUBLIC && kind != GRUU_TEMP)
        return NSBC_INVAL;
    /* 已签发过同类且同周期 GRUU 则幂等返回；旧周期 temp-GRUU 原地换发（旧 token 失效且不额外占配额） */
    for (int i = 0; i < e->n_gruu; ++i) {
        gruu_rec_t *it = &e->gruu[i];
        if (it->used && it->kind == kind && strcmp(it->aor, aor) == 0) {
            if (kind == GRUU_PUBLIC || it->salt_epoch_ms == e->cfg.salt_epoch_ms) {
                need = strlen(it->opaque);
                if (need >= cap)
                    return NSBC_NOSPC;
                memcpy(out, it->opaque, need + 1);
                return NSBC_OK;
            }
            stale_idx = i;
        }
    }
    if (stale_idx >= 0) {
        slot = &e->gruu[stale_idx];
    } else if (e->n_gruu < REGENH_GRANT_CAP) {
        slot = &e->gruu[e->n_gruu];
    } else {
        return NSBC_NOSPC;
    }

    tok[0] = '\0';
    if (kind == GRUU_TEMP) {
        /* temp-GRUU 用 CSPRNG 64bit（16 hex 字符）随机 token，避免由 FNV 反推任何内部状态 */
        if (nsbc_rand_token(tok, sizeof(tok), 16) != NSBC_OK || !tok[0])
            return NSBC_ERR;
    } else {
        uint64_t h = fnv1a(aor, e->pub_salt ^ fnv1a(e->cfg.secret, 1469598103934665603ULL));
        b64url(h, tok, sizeof(tok));
    }
    need = strlen(tok);
    if (need == 0 || need >= cap || need >= sizeof(slot->opaque))
        return NSBC_NOSPC;

    gruu_rec_t nr;
    memset(&nr, 0, sizeof(nr));
    snprintf(nr.aor, sizeof(nr.aor), "%s", aor);
    snprintf(nr.opaque, sizeof(nr.opaque), "%s", tok);
    nr.kind = kind;
    nr.salt_epoch_ms = (kind == GRUU_TEMP) ? e->cfg.salt_epoch_ms : 0;
    *slot = nr;
    slot->used = 1;
    if (slot == &e->gruu[e->n_gruu])
        e->n_gruu++;
    memcpy(out, slot->opaque, need + 1);
    return NSBC_OK;
}

int gruu_resolve(reg_enh_t *e, const char *opaque,
                 char *aor_out, size_t cap, gruu_kind_t *kind_out)
{
    int i;
    if (e == NULL || opaque == NULL || aor_out == NULL || cap == 0)
        return NSBC_INVAL;
    for (i = 0; i < e->n_gruu; ++i) {
        const gruu_rec_t *r = &e->gruu[i];
        if (r->used && r->kind == GRUU_TEMP &&
            r->salt_epoch_ms != e->cfg.salt_epoch_ms)
            continue;   /* 换盐后旧 temp-GRUU 立即失效 */
        if (r->used && strcmp(r->opaque, opaque) == 0) {
            if (strlen(r->aor) >= cap)
                return NSBC_NOSPC;
            snprintf(aor_out, cap, "%s", r->aor);
            if (kind_out != NULL)
                *kind_out = r->kind;
            return NSBC_OK;
        }
    }
    return NSBC_NOENT;
}

/* 在参数区（形如 ;q=0.8;expires=600，token 视图）定位 q 值小数 */
int reg_parse_q(const sip_tok_t *tp, int *q_milli)
{
    const char *p;
    const char *end;
    int whole = 0, frac = 0, ndig = 0, found = 0;
    if (tp == NULL || q_milli == NULL || tp->p == NULL)
        return NSBC_INVAL;
    p = tp->p;
    end = p + tp->len;
    while (p + 2 < end) {
        if ((p[0] == ';' || p[0] == ' ' || p[0] == '\t') &&
            (p[1] == 'q' || p[1] == 'Q') && p[2] == '=') {
            p += 3;
            found = 1;
            break;
        }
        ++p;
    }
    if (!found) {
        *q_milli = 1000; /* 缺省 1.000 */
        return NSBC_OK;
    }
    while (p < end && (*p == ' ' || *p == '\t'))
        ++p;
    if (p >= end || *p < '0' || *p > '9')
        return NSBC_INVAL;
    while (p < end && *p >= '0' && *p <= '9') {
        whole = whole * 10 + (*p - '0');
        ++p;
    }
    if (p < end && *p == '.') {
        ++p;
        while (p < end && *p >= '0' && *p <= '9' && ndig < 3) {
            frac = frac * 10 + (*p - '0');
            ++ndig;
            ++p;
        }
    }
    while (ndig < 3) {
        frac *= 10;
        ++ndig;
    }
    if (whole > 1 || (whole == 1 && frac > 0))
        return NSBC_INVAL; /* q ∈ [0,1] */
    *q_milli = whole * 1000 + frac;
    return NSBC_OK;
}

static int grant_add(reg_enh_t *e, const char *tenant, const char *subject,
                     const char *prefix)
{
    grant_rec_t *g;
    int i;
    if (e == NULL || tenant == NULL || subject == NULL || prefix == NULL)
        return NSBC_INVAL;
    for (i = 0; i < e->n_grants; ++i) {
        if (e->grants[i].used &&
            strcmp(e->grants[i].tenant, tenant) == 0 &&
            strcmp(e->grants[i].subject, subject) == 0 &&
            strcmp(e->grants[i].prefix, prefix) == 0)
            return NSBC_OK;
    }
    if (e->n_grants >= REGENH_GRANT_CAP)
        return NSBC_NOSPC;
    g = &e->grants[e->n_grants++];
    g->used = 1;
    snprintf(g->tenant, sizeof(g->tenant), "%s", tenant);
    snprintf(g->subject, sizeof(g->subject), "%s", subject);
    snprintf(g->prefix, sizeof(g->prefix), "%s", prefix);
    return NSBC_OK;
}

static int grant_match(reg_enh_t *e, const char *tenant,
                       const char *subject, const char *user)
{
    int i;
    for (i = 0; i < e->n_grants; ++i) {
        const grant_rec_t *g = &e->grants[i];
        size_t plen;
        if (!g->used || strcmp(g->tenant, tenant) != 0 ||
            strcmp(g->subject, subject) != 0)
            continue;
        plen = strlen(g->prefix);
        if (strncmp(g->prefix, user, plen) == 0 && strlen(user) >= plen)
            return 1;
    }
    return 0;
}

int reg3p_grant_add(reg_enh_t *e, const char *tenant,
                    const char *from_user, const char *to_prefix)
{
    return grant_add(e, tenant, from_user, to_prefix);
}

int reg3p_check(reg_enh_t *e, const char *tenant,
                const char *from_user, const char *to_user)
{
    if (e == NULL || tenant == NULL || from_user == NULL ||
        to_user == NULL)
        return NSBC_INVAL;
    return grant_match(e, tenant, from_user, to_user)
               ? NSBC_OK : NSBC_PERM_DENIED;
}

int reg_range_grant(reg_enh_t *e, const char *tenant,
                    const char *account, const char *prefix)
{
    return grant_add(e, tenant, account, prefix);
}

int reg_range_check(reg_enh_t *e, const char *tenant,
                    const char *account, const char *aor_user)
{
    if (e == NULL || tenant == NULL || account == NULL ||
        aor_user == NULL)
        return NSBC_INVAL;
    return grant_match(e, tenant, account, aor_user)
               ? NSBC_OK : NSBC_PERM_DENIED;
}

int reg_throttle_validate(int ip_cps, int aor_cps, int global_cps)
{
    /* 粗口径：单 AoR 不可能超过单 IP 桶；单 IP×64（粗放大系数）不超
     * 全局桶，避免三级桶语义倒挂（接线批把 64 提为配置并加单测）。
     * 0 表示该级别不限流（开源默认），负数才非法。
     * 限流开启（>0）的级别之间必须满足约束。 */
    if (ip_cps < 0 || aor_cps < 0 || global_cps < 0)
        return NSBC_INVAL;
    /* 如果全部为 0（全不限流），直接 OK */
    if (ip_cps == 0 && aor_cps == 0 && global_cps == 0)
        return NSBC_OK;
    /* 限流开启的级别之间仍需满足约束 */
    if (aor_cps > ip_cps || (ip_cps > 0 && global_cps > 0 && (long long)ip_cps * 64 > global_cps))
        return NSBC_INVAL;
    return NSBC_OK;
}

void reg_sync_set_ops(reg_enh_t *e, const reg_sync_ops_t *ops)
{
    if (e == NULL)
        return;
    if (ops == NULL) {
        memset(&e->sync, 0, sizeof(e->sync));
        return;
    }
    e->sync = *ops;
}

int reg_sync_publish(reg_enh_t *e, const char *aor, const char *contact,
                     int expires_s, int removed)
{
    int rc1 = NSBC_OK, rc2 = NSBC_OK;
    if (e == NULL || aor == NULL || contact == NULL)
        return NSBC_INVAL;
    if (e->sync.persist != NULL) {
        rc1 = e->sync.persist(e->sync.ud, aor, contact, expires_s, removed);
    }
    if (e->sync.cluster_sync != NULL) {
        rc2 = e->sync.cluster_sync(e->sync.ud, aor, contact, expires_s,
                                   removed);
    }
    return rc1 != NSBC_OK ? rc1 : rc2;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
