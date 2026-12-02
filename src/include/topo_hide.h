#ifndef NSBC_TOPO_HIDE_H
#define NSBC_TOPO_HIDE_H

/* 拓扑隐藏（REQ-SEC-004，P0 接线批 2026-12-02）
 *
 * 入向（ingress，来自不可信域）：剥离上游私网 Via 分支参数/Received、
 * Record-Route 中的内网地址、Server/User-Agent、私有 P-* 头；
 * 出向（egress）：wire-format 行级剥离，Contact/Record-Route host 改边缘名
 * （rewrite_contact 需要 edge_name 配置，P0 默认关），隐私保护剥 PAI/PPAI。
 * 对可信中继（域间白名单 trusted_net_cidr 匹配）不剥 PAI（来号码需要），
 * 仅剥 Server/UA/Organization 指纹项。
 * 分层：sip（2）；纯消息改写，无网络/业务依赖。
 */
#include "nsbc_common.h"
#include "sip_msg.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TOPO_NAME_MAX 96

typedef struct {
    int  strip_via_branch;       /* 入向剥上游 Via 链（整链剥：入向 Via 来自对端） */
    int  strip_record_route;     /* 剥内部 RR（入向 + egress P-Route 指纹） */
    int  rewrite_contact;         /* Contact/RR host→edge_name（需配 edge_name） */
    int  strip_server_ua;        /* 剥 Server/User-Agent/Organization 指纹 */
    int  strip_p_headers;        /* 剥 P-Asserted/P-Preferred/P-Early-Media */
    int  privacy_id;              /* RFC 3323：强制 Privacy: id + PAI 匿名化（legacy）*/
    int  privacy_critical;        /* RFC 3323：Privacy: id;critical（legacy，用 privacy_mode 替代）*/
    char privacy_mode[32];        /* P4-3：RFC 3323 多模式 "none"/"id"/"user"/"critical"/"id;critical" */
    int  strip_fingerprints;      /* 批量剥指纹开关（=1 等价 strip_server_ua + 强制去 UA/Server） */
    char edge_name[TOPO_NAME_MAX]; /* 对外边缘标识（SIP URI host） */
    char user_agent[TOPO_NAME_MAX];/* 全局 UA 串（cfg sip.user_agent） */
    char trusted_net_cidr[256];   /* 可信域间中继网段（CIDR 列表，空=全网不可信） */
} topo_pol_t;

/* 运行时 API（cfg 热加载每次自动刷新，CGF_HOT 项即时生效）*/
void topo_policy_default(topo_pol_t *p);
const topo_pol_t *topo_policy_get(void);
int  topo_enabled(void);              /* cfg sip.topo_hide.enabled 开关 */

/* 入向清洗：trusted=1 表示对端为可信域间中继（保留 PAI/RR，仅剥指纹项）*/
int topo_ingress(sip_msg_t *msg, const topo_pol_t *p, int trusted);
/* sip_msg_t 级 egress 改写（P0：仅剥 Server/UA 指纹；P1：Contact host rewrite）*/
int topo_egress(sip_msg_t *msg, const topo_pol_t *p, int trusted);

/* wire-format SIP buffer 行级剥离 —— 给 sip_txn t_send 前用。
 * ★ P1-4 ZERO-MALLOC：调用者预分配 out buffer（cap ≥ in_len + 8），
 *   函数内部零 malloc。返回 NSBC_OK → out/out_len 填好；
 *   NSBC_NOMATCH → out 未改（无需剥离）；NSBC_NOMEM → out_cap 不够。*/
int topo_egress_strip_raw(const char *in, size_t in_len,
                          char *out, size_t out_cap, size_t *out_len);

/* UA 串选择：配置空→固定中性串（不暴露产品/版本） */
const char *topo_user_agent(const topo_pol_t *p);

/* 单头剥离原语：从 sip_msg_t hdrs[] in-place 剥离同类型所有头，
 * 返回实际剥离头数（0 表示不存在，NSBC_INVAL 参数错）*/
int topo_strip_header(sip_msg_t *msg, sip_hdr_type_t ht);

/* P3 批量剥离原语：types[] 数组里的所有头类型一次 collect + 一次 rebuild。
 * 比多次单 type strip 高效（同类型链重建一次）。
 * 返回：总剥掉头数；NSBC_INVAL 参数非法。*/
int topo_strip_headers(sip_msg_t *msg, const sip_hdr_type_t *types, int n_types);

#ifdef __cplusplus
}
#endif
#endif /* NSBC_TOPO_HIDE_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
