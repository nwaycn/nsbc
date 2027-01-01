#include "patmatch.h"
#include "log.h"

#include <ctype.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

/* P1-2：PM_REGEX 线程局部 match_data 缓存（匹配热路径零 malloc/free，线程退出由析构函数回收）。
 * ovector 对数按遇到的最大捕获组数 cap_groups+1 分配且只增不减；
 * 小捕获组数 pattern 复用更大缓冲完全安全（rc 仍返回实际命中组数，pcre2_substring_copy_bynumber
 * 仅按 i < rc 读取对应组，不受 ovector 容量放大影响）。 */
#define PM_PCRE2_MATCH_LIMIT 200000u   /* 单次匹配回溯步数上限，防灾难性回溯拖垮 reactor */

typedef struct pm_tls_md {
    pcre2_match_data *md;
    uint32_t cap_groups;   /* 当前 md 分配时对应的 pattern 捕获组数 */
    pcre2_match_context *mctx; /* 线程局部匹配上下文（match_limit），随 TLS 析构释放 */
} pm_tls_md_t;

static pthread_once_t g_pm_tls_once = PTHREAD_ONCE_INIT;
static pthread_key_t  g_pm_tls_key;
static int            g_pm_tls_key_ok = 0;

static void pm_tls_md_free(void *arg)
{
    pm_tls_md_t *t = (pm_tls_md_t *)arg;
    if (!t) return;
    if (t->md) pcre2_match_data_free(t->md);
    if (t->mctx) pcre2_match_context_free(t->mctx);
    free(t);
}

static void pm_tls_make_key(void)
{
    if (pthread_key_create(&g_pm_tls_key, pm_tls_md_free) == 0)
        g_pm_tls_key_ok = 1;
}

int pm_init(pm_pattern_t *p, pm_type_t type, const char *pattern,
            uint8_t min_len, uint8_t max_len)
{
    if (!p || !pattern)
        return NSBC_INVAL;

    memset(p, 0, sizeof(*p));
    p->type = type;
    p->min_len = min_len;
    p->max_len = max_len ? max_len : 255;

    size_t n = strlen(pattern);
    if (n >= sizeof(p->pattern))
        return NSBC_INVAL;
    memcpy(p->pattern, pattern, n + 1);

    if (type == PM_REGEX) {
        int ec = 0;
        PCRE2_SIZE eo = 0;
        p->re = pcre2_compile((PCRE2_SPTR)pattern, n,
                              PCRE2_ANCHORED | PCRE2_ENDANCHORED,
                              &ec, &eo, NULL);
        if (!p->re) {
            /* 取出 PCRE2 错误文本 */
            char emsg[256];
            pcre2_get_error_message(ec, (PCRE2_UCHAR *)emsg, sizeof(emsg));
            llog(LOG_ERR, "pm", "pcre2_compile FAIL: pattern='%s' ec=%d eo=%zu msg='%s'",
                 pattern, ec, eo, emsg);
            return NSBC_INVAL;
        }
#ifdef PCRE2_JIT
        pcre2_jit_compile(p->re, PCRE2_JIT_COMPLETE);
#endif
        llog(LOG_INFO, "pm", "pcre2_compile OK: pattern='%s'", pattern);
    }
    return NSBC_OK;
}

void pm_fini(pm_pattern_t *p)
{
    if (p && p->re) {
        pcre2_code_free(p->re);
        p->re = NULL;
    }
}

static int all_digits(const char *s)
{
    for (; *s; ++s)
        if (!isdigit((unsigned char)*s))
            return 0;
    return 1;
}

/* 判断数字 d 是否落在 [...] 字符类中（支持逗号分隔与 '-' 区间） */
static int digit_in_class(const char *cls, size_t n, char d)
{
    int negate = 0;
    size_t i = 0;
    if (i < n && cls[i] == '^') { negate = 1; i++; }
    int hit = 0;
    for (; i < n; ++i) {
        char a = cls[i];
        if (a == ',') continue;
        if (a >= '0' && a <= '9' && i + 2 < n && cls[i + 1] == '-' &&
            cls[i + 2] >= '0' && cls[i + 2] <= '9') {
            char b = cls[i + 2];
            if (d >= a && d <= b) hit = 1;
            i += 2;
            continue;
        }
        if (d == a) hit = 1;
    }
    return negate ? !hit : hit;
}

/* 电话通配: 兼容可选前导 '_'，X = 0-9, N = 2-9, Z = 1-9，[...] 字符类，
 * 末尾 '.' 匹配后续 0..n 个数字，非末尾 '.' 匹配 1 位数字，其余字符字面相等 */
static int match_digit_wild(const char *pat, const char *digits)
{
    size_t j = 0;
    if (*pat == '_') pat++;   /* 容忍带下划线前缀的 PM_DIGIT pattern（如 "_[123]XX"） */
    for (size_t i = 0; pat[i]; ++i) {
        char c = pat[i];
        if (c == '.' && pat[i + 1] == '\0') {
            /* 末尾 '.'：剩余必须为纯数字（0 位或多位的后缀通配） */
            return all_digits(digits + j);
        }
        if (!digits[j])
            return 0;
        char d = digits[j];
        if (c == '[') {
            size_t k = i + 1;
            while (pat[k] && pat[k] != ']') ++k;
            if (pat[k] != ']' || !isdigit((unsigned char)d))
                return 0;
            if (!digit_in_class(pat + i + 1, k - (i + 1), d))
                return 0;
            i = k;   /* for 循环 ++i 跳到 ']' 之后 */
            j++;
            continue;
        }
        switch (c) {
        case 'X':
            if (!isdigit((unsigned char)d)) return 0;
            break;
        case 'N':
            if (d < '2' || d > '9') return 0;
            break;
        case 'Z':
            if (d < '1' || d > '9') return 0;
            break;
        case '.':
            if (!isdigit((unsigned char)d)) return 0;
            break;
        default:
            if (c != d) return 0;
            break;
        }
        j++;
    }
    return digits[j] == '\0'; /* 长度必须一致 */
}

int pm_match(const pm_pattern_t *p, const char *digits)
{
    char groups[PM_MAX_GROUPS][PM_GROUP_SZ];
    memset(groups, 0, sizeof(groups));
    return pm_match_groups(p, digits, groups);
}

int pm_match_groups(const pm_pattern_t *p, const char *digits,
                    char out_groups[PM_MAX_GROUPS][PM_GROUP_SZ])
{
    if (!p || !digits || !out_groups)
        return NSBC_INVAL;

    /* 所有路径保证 out_groups 初始化且 NUL 结尾 */
    for (int i = 0; i < PM_MAX_GROUPS; ++i)
        out_groups[i][0] = '\0';

    /* 非 REGEX 路径：out_groups[0] = 完整匹配串（= digits 原文） */
    size_t len = strlen(digits);
    if (len >= PM_GROUP_SZ) len = PM_GROUP_SZ - 1;

    switch (p->type) {
    case PM_EXACT:
        if (strcmp(p->pattern, digits) != 0) return 0;
        memcpy(out_groups[0], digits, len); out_groups[0][len] = '\0';
        return 1;

    case PM_PREFIX:
        if (!all_digits(digits) || len < strlen(p->pattern)) return 0;
        if (strncmp(p->pattern, digits, strlen(p->pattern)) != 0) return 0;
        memcpy(out_groups[0], digits, len); out_groups[0][len] = '\0';
        return 1;

    case PM_RANGE: {
        if (!all_digits(digits) || len < p->min_len || len > p->max_len) return 0;
        if (p->pattern[0] != '\0') {
            size_t pl = strlen(p->pattern);
            if (len < pl || strncmp(p->pattern, digits, pl) != 0) return 0;
        }
        memcpy(out_groups[0], digits, len); out_groups[0][len] = '\0';
        return 1;
    }

    case PM_DIGIT:
        if (!match_digit_wild(p->pattern, digits)) return 0;
        memcpy(out_groups[0], digits, len); out_groups[0][len] = '\0';
        return 1;

    case PM_REGEX: {
        llog(LOG_DEBUG, "pm", "pm_match_groups: re=%p digits='%s' pattern='%s'",
             (void*)p->re, digits, p->pattern);
        if (!p->re) {
            llog(LOG_DEBUG, "pm", "pm_match_groups: PM_REGEX but re=NULL pattern='%s'", p->pattern);
            return 0;
        }

        /* P1-2：按 pattern 实际捕获组数确保 TLS ovector 足够大（cap_count+1 对），
         * 杜绝缓冲不足导致 pcre2_match 返回 rc=0 被误判为未命中。
         * pcre2_pattern_info 仅内存读整数，无堆分配。 */
        uint32_t cap_count = 0;
        pcre2_pattern_info(p->re, PCRE2_INFO_CAPTURECOUNT, &cap_count);

        pcre2_match_data *md = NULL;
        pcre2_match_context *mctx = NULL;
        int temp_md = 0;
        if (pthread_once(&g_pm_tls_once, pm_tls_make_key) == 0 && g_pm_tls_key_ok) {
            pm_tls_md_t *tls = (pm_tls_md_t *)pthread_getspecific(g_pm_tls_key);
            if (!tls) {
                tls = (pm_tls_md_t *)calloc(1, sizeof(*tls));
                if (tls && pthread_setspecific(g_pm_tls_key, tls) != 0) {
                    free(tls);
                    tls = NULL;
                }
            }
            if (tls) {
                if (!tls->mctx) {
                    /* 线程局部 match context：限制单次匹配回溯步数防 ReDoS */
                    tls->mctx = pcre2_match_context_create(NULL);
                    if (tls->mctx)
                        pcre2_set_match_limit(tls->mctx, PM_PCRE2_MATCH_LIMIT);
                }
                mctx = tls->mctx;
                if (!tls->md || tls->cap_groups < cap_count) {
                    /* 仅在首次匹配或遇到更大捕获组数 pattern 时分配一次，之后永久复用 */
                    pcre2_match_data *nmd = pcre2_match_data_create(cap_count + 1u, NULL);
                    if (nmd) {
                        if (tls->md) pcre2_match_data_free(tls->md);
                        tls->md = nmd;
                        tls->cap_groups = cap_count;
                    }
                }
                /* 只有容量确认足够（或 0 捕获组）才复用 TLS md；扩容失败落入临时分配兜底 */
                if (tls->md && tls->cap_groups >= cap_count)
                    md = tls->md;
            }
        }

        if (!md) {
            /* TLS 不可用 / OOM 兜底：退回原按 pattern 临时分配方式 */
            md = pcre2_match_data_create_from_pattern(p->re, NULL);
            temp_md = 1;
            if (!md) {
                llog(LOG_DEBUG, "pm", "pm_match_groups: pcre2_match_data_create FAIL");
                return 0;
            }
        }

        int rc = pcre2_match(p->re, (PCRE2_SPTR)digits, strlen(digits), 0, 0, md, mctx);
        if (rc <= 0) {
            if (rc < 0 && rc != PCRE2_ERROR_NOMATCH) {
                char emsg[256];
                pcre2_get_error_message(rc, (PCRE2_UCHAR *)emsg, sizeof(emsg));
                llog(LOG_DEBUG, "pm", "pm_match_groups: pcre2_match rc=%d msg='%s'", rc, emsg);
            }
            if (temp_md) pcre2_match_data_free(md);   /* TLS 缓存不在此释放，交由线程析构函数回收 */
            return 0;
        }
        /* rc = 组 0 的索引；最大捕获组数 = min(rc, PM_MAX_GROUPS) */
        int max_g = rc < PM_MAX_GROUPS ? rc : PM_MAX_GROUPS;
        for (int i = 0; i < max_g; ++i) {
            PCRE2_SIZE out = PM_GROUP_SZ;
            out_groups[i][0] = '\0';
            int crc = pcre2_substring_copy_bynumber(md, (uint32_t)i,
                                                    (PCRE2_UCHAR *)out_groups[i], &out);
            if (crc < 0) {
                /* 组长度超过 PM_GROUP_SZ 时拷贝返回 PCRE2_ERROR_NOMEMORY 且不保证终止：
                 * fail-closed 返回不命中，绝不用截断/未终止的组替换号码 */
                out_groups[i][0] = '\0';
                llog(LOG_DEBUG, "pm",
                     "pm_match_groups: group[%d] copy failed rc=%d (limit %d) → no match",
                     i, crc, PM_GROUP_SZ);
                if (temp_md) pcre2_match_data_free(md);
                return 0;
            }
            size_t term = (out < PM_GROUP_SZ) ? (size_t)out : (PM_GROUP_SZ - 1u);
            out_groups[i][term] = '\0';
        }
        if (temp_md) pcre2_match_data_free(md);
        llog(LOG_DEBUG, "pm", "pm_match_groups: rc=%d groups=%d ($0='%s' $1='%s')",
             rc, max_g, out_groups[0], max_g > 1 ? out_groups[1] : "(none)");
        return 1;
    }
    }
    return 0;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
