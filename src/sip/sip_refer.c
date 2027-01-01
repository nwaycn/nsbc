/* REFER 原语
 * REQ-SIP-002（REFER 方法）/ REQ-PBX-SS-001（转接信令载体）
 *
 * 业务（咨询转/盲转/Replaces 接续）在 b2bua 组合根装配；本文件仅解析/
 * 渲染/状态机，零业务决策。
 * 支持：RFC 3515（REFER/NOTIFY sipfrag）、RFC 3891（Replaces，含 Refer-To
 * URI 参数内的 ?Replaces=）、RFC 3892（Referred-By）、RFC 4488（norefersub）。
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE      /* memmem */
#endif
#include "sip_refer.h"
#include <strings.h>   /* strncasecmp */

/* ---- 小工具：切片 trim / 大小写无关子串定位 / 百分号解码 ---- */

static void tok_trim(sip_tok_t *t)
{
    if (t == NULL || t->p == NULL) return;
    while (t->len > 0 && (t->p[0] == ' ' || t->p[0] == '\t')) {
        t->p++;
        t->len--;
    }
    while (t->len > 0 &&
           (t->p[t->len - 1] == ' ' || t->p[t->len - 1] == '\t'))
        t->len--;
}

static int hexval(unsigned char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 百分号解码（RFC 3986）。src 可含 %XX；非法序列原样保留。
 * 返回写入字节数（不含 '\0'），失败返回 -1。 */
static int pct_decode(const char *src, size_t slen, char *dst, size_t cap)
{
    size_t i = 0, o = 0;
    if (src == NULL || dst == NULL || cap == 0) return -1;
    while (i < slen) {
        if (src[i] == '%' && i + 2 < slen) {
            int hi = hexval((unsigned char)src[i + 1]);
            int lo = hexval((unsigned char)src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                if (o + 1 >= cap) return -1;
                dst[o++] = (char)((hi << 4) | lo);
                i += 3;
                continue;
            }
        }
        if (o + 1 >= cap) return -1;
        dst[o++] = src[i++];
    }
    dst[o] = '\0';
    return (int)o;
}

int refer_parse(const sip_msg_t *msg, refer_req_t *out)
{
    sip_hdr_t *h;
    if (msg == NULL || out == NULL || msg->method != SIP_M_REFER)
        return NSBC_INVAL;
    memset(out, 0, sizeof(*out));

    h = sip_hdr_get(msg, SIP_H_REFER_TO);
    if (h == NULL || h->value.p == NULL || h->value.len == 0)
        return NSBC_PROTO; /* RFC3515：缺 Refer-To 回 400 */
    out->refer_to = h->value;

    /* Refer-To:  "<sip:user@host?Replaces=...;norefersub>" (可带显示名) */
    const char *gt = NULL;
    {
        const char *vp = h->value.p;
        size_t vl = h->value.len;
        const char *lt = memchr(vp, '<', vl);
        const char *uri_p;
        size_t uri_len;
        if (lt != NULL) {
            gt = memchr(lt + 1, '>', vl - (size_t)(lt + 1 - vp));
            if (gt == NULL)
                return NSBC_PROTO; /* '<' 无 '>' 闭合：畸形 name-addr，由上层回 400 */
            uri_p = lt + 1;
            uri_len = (size_t)(gt - uri_p);
        } else {
            /* 裸 addr-spec：去掉首尾空白，严格限制在头切片 [vp, vp+vl) 内 */
            uri_p = vp;
            uri_len = vl;
            while (uri_len > 0 && (*uri_p == ' ' || *uri_p == '\t')) { uri_p++; uri_len--; }
            while (uri_len > 0 && (uri_p[uri_len - 1] == ' ' || uri_p[uri_len - 1] == '\t')) uri_len--;
        }
        out->refer_to_uri.p = uri_p;
        out->refer_to_uri.len = uri_len;

        /* URI 参数从 '?' 开始，到 URI 末尾（'>' 前或头值尾）为止。 */
        {
            const char *q = memchr(uri_p, '?', uri_len);
            const char *end = uri_p + uri_len;
            if (q != NULL && q + 1 < end) {
                const char *p = q + 1;
                while (p < end) {
                    const char *seg = p;
                    while (p < end && *p != '&') p++;
                    {
                        const char *kend = seg;
                        const char *val = NULL;
                        size_t vlen = 0;
                        while (kend < p && *kend != '=') kend++;
                        if (kend < p && *kend == '=') {
                            val = kend + 1;
                            vlen = (size_t)(p - val);
                        }
                        size_t klen = (size_t)(kend - seg);
                        while (klen > 0 && (seg[klen - 1] == ' ' || seg[klen - 1] == '\t'))
                            klen--;
                        if (klen == 10 && strncasecmp(seg, "norefersub", 10) == 0) {
                            out->no_refersub = 1;
                        } else if (klen == 8 && strncasecmp(seg, "Replaces", 8) == 0 &&
                                   val != NULL && vlen > 0) {
                            int n = pct_decode(val, vlen, out->uri_repl_buf,
                                               sizeof(out->uri_repl_buf));
                            if (n > 0) {
                                sip_tok_t t;
                                t.p = out->uri_repl_buf;
                                t.len = (size_t)n;
                                if (refer_parse_replaces(&t, &out->uri_replaces) == NSBC_OK) {
                                    out->has_uri_replaces = 1;
                                }
                            }
                        }
                    }
                    if (p < end && *p == '&') p++;
                }
            }
        }
    }

    /* RFC 4488：norefersub 头参数在 Refer-To 的 URI 之后（<> 之后，或裸 URI 的 ';' 参数区）。
     * 按 ';' 分隔的完整 token 大小写不敏感比较，避免 URI 用户名含 norefersub 时误判。 */
    if (!out->no_refersub) {
        const char *hp = NULL;
        const char *hend = h->value.p + h->value.len;
        if (gt) {
            hp = gt + 1;
        } else {
            /* 裸 URI：跳过 URI 主体（到首个 ';' 或 '?' 前），仅扫后续 ';' 参数 */
            const char *semi = memchr(h->value.p, ';', h->value.len);
            if (semi) hp = semi;
        }
        while (hp && hp < hend) {
            if (*hp != ';') { hp++; continue; }
            hp++; /* 跳过 ';' */
            const char *ks = hp;
            while (hp < hend && *hp != ';') hp++;
            const char *ke = ks;
            while (ke < hp && *ke != '=') ke++;
            while (ke > ks && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
            while (ks < ke && (*ks == ' ' || *ks == '\t')) ks++;
            if ((size_t)(ke - ks) == 10 && strncasecmp(ks, "norefersub", 10) == 0)
                out->no_refersub = 1;
        }
    }

    h = sip_hdr_get(msg, SIP_H_REFERRED_BY);
    if (h != NULL && h->value.p != NULL)
        out->referred_by = h->value;

    /* Replaces：独立头优先，其次 Refer-To URI 参数。 */
    h = sip_hdr_get(msg, SIP_H_REPLACES);
    if (h != NULL && h->value.p != NULL && h->value.len > 0) {
        if (refer_parse_replaces(&h->value, &out->replaces) != NSBC_OK)
            return NSBC_PROTO;
        out->has_replaces = 1;
    } else if (out->has_uri_replaces) {
        out->replaces = out->uri_replaces;
        out->has_replaces = 1;
    }
    return NSBC_OK;
}

int refer_parse_replaces(const sip_tok_t *param, refer_replaces_t *out)
{
    /* RFC 3891 §3：Call-ID;to-tag=t;from-tag=f;early-only */
    const char *p, *end, *seg;
    if (param == NULL || out == NULL || param->p == NULL ||
        param->len == 0)
        return NSBC_INVAL;
    memset(out, 0, sizeof(*out));

    p = param->p;
    end = p + param->len;
    seg = p;
    while (p < end && *p != ';') p++;
    out->callid.p = seg;
    out->callid.len = (size_t)(p - seg);
    tok_trim(&out->callid);
    if (out->callid.len == 0)
        return NSBC_PROTO;

    while (p < end) {
        const char *kstart, *kend, *val = NULL;
        size_t klen, vlen = 0;
        if (*p == ';') p++;
        kstart = p;
        while (p < end && *p != ';' && *p != '=') p++;
        kend = p;
        while (kstart < kend && (*kstart == ' ' || *kstart == '\t')) kstart++;
        while (kend > kstart && (kend[-1] == ' ' || kend[-1] == '\t')) kend--;
        klen = (size_t)(kend - kstart);
        if (p < end && *p == '=') {
            p++;
            val = p;
            while (p < end && *p != ';') p++;
            vlen = (size_t)(p - val);
            while (vlen > 0 && (*val == ' ' || *val == '\t')) { val++; vlen--; }
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
        }
        if (klen == 6 && strncasecmp(kstart, "to-tag", 6) == 0 && val != NULL) {
            out->to_tag.p = val;
            out->to_tag.len = vlen;
        } else if (klen == 8 && strncasecmp(kstart, "from-tag", 8) == 0 && val != NULL) {
            out->from_tag.p = val;
            out->from_tag.len = vlen;
        } else if (klen == 10 && strncasecmp(kstart, "early-only", 10) == 0) {
            out->early_only = 1;
        }
        /* 未知参数忽略 */
    }
    return NSBC_OK;
}

int refer_sipfrag_render(int status, const char *reason,
                         char *buf, size_t cap, size_t *out_len)
{
    int n;
    if (buf == NULL || cap == 0 || status < 100 || status > 699)
        return NSBC_INVAL;
    n = snprintf(buf, cap, "SIP/2.0 %d %s\r\n\r\n", status,
                 reason != NULL ? reason : "");
    if (n < 0 || (size_t)n >= cap)
        return NSBC_NOSPC;
    if (out_len != NULL)
        *out_len = (size_t)n;
    return NSBC_OK;
}

int refer_state_next(refer_state_t cur, refer_state_t want)
{
    /* 合法迁移：RCVD→STARTED→ALERTING→CONNECTED/FAILED；任意态→FAILED */
    if (want == REFER_ST_FAILED)
        return NSBC_OK;
    switch (cur) {
    case REFER_ST_NONE:
        return want == REFER_ST_RCVD ? NSBC_OK : NSBC_INVAL;
    case REFER_ST_RCVD:
        return want == REFER_ST_STARTED ? NSBC_OK : NSBC_INVAL;
    case REFER_ST_STARTED:
        return (want == REFER_ST_ALERTING || want == REFER_ST_CONNECTED)
                   ? NSBC_OK : NSBC_INVAL;
    case REFER_ST_ALERTING:
        return want == REFER_ST_CONNECTED ? NSBC_OK : NSBC_INVAL;
    default:
        return NSBC_INVAL;
    }
}

static int tok_eq_str(const sip_tok_t *t, const char *s, size_t slen)
{
    if (t == NULL || t->p == NULL || s == NULL) return 0;
    return t->len == slen && slen > 0 && memcmp(t->p, s, slen) == 0;
}

int refer_replaces_match(const refer_replaces_t *r,
                         const char *callid, size_t cid_len,
                         const char *to_tag, size_t tt_len,
                         const char *from_tag, size_t ft_len)
{
    /* RFC 3891：三元组必须全部匹配；缺失任一项视为无法匹配。 */
    if (r == NULL || callid == NULL || to_tag == NULL || from_tag == NULL)
        return NSBC_INVAL;
    if (r->callid.p == NULL || r->callid.len == 0 ||
        r->to_tag.p == NULL || r->to_tag.len == 0 ||
        r->from_tag.p == NULL || r->from_tag.len == 0)
        return NSBC_PROTO;
    if (!tok_eq_str(&r->callid, callid, cid_len) ||
        !tok_eq_str(&r->to_tag, to_tag, tt_len) ||
        !tok_eq_str(&r->from_tag, from_tag, ft_len))
        return NSBC_NOENT;
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
