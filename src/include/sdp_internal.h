#ifndef NSBC_SDP_INTERNAL_H
#define NSBC_SDP_INTERNAL_H

/* parse/sdp 模块内部跨文件声明（公共 API 见 sdp.h） */

#include "sdp.h"

/* 严格无符号整数解析并限制最大值：逐位检查上溢，拒绝负号/非数字/超范围，
 * 杜绝长数字串溢出 long 后被 (int) 截断绕回小正数（如端口、PT、带宽）。 */
static inline int sdp_parse_ulong_max(const char *p, size_t len,
                                      long maxv, long *out)
{
    if (!p || !out || len == 0 || maxv < 9)
        return 0;
    long v = 0;
    for (size_t i = 0; i < len; ++i) {
        char c = p[i];
        if (c < '0' || c > '9')
            return 0;
        long d = (long)(c - '0');
        if (v > (maxv - d) / 10)
            return 0;
        v = v * 10 + d;
    }
    *out = v;
    return 1;
}

/* sdp_attr.c */
sdp_dir_t sdp_dir_from_flag(const char *p, size_t len);
nsbc_rc_t sdp_parse_conn(const sip_tok_t *v, sdp_conn_t *c);
nsbc_rc_t sdp_parse_rtpmap_val(const sip_tok_t *v, int *pt,
                               sip_tok_t *enc, sip_tok_t *rate,
                               sip_tok_t *channels);
nsbc_rc_t sdp_parse_rtcp_attr(const sdp_attr_t *a, int *port,
                              sdp_conn_t *c, int *has_conn);

#endif /* NSBC_SDP_INTERNAL_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
