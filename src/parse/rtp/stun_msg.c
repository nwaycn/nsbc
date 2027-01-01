/* STUN 报文解析/构造——粗骨架（RFC 5389，REQ-NAT-001）
 *
 * 接线批补：stun_build_binding_resp（含 XOR-MAPPED-ADDRESS）、
 * LONG-TREM 认证（user/realm/nonce/MI）与 FINGERPRINT 末位重写。
 */
#include "stun_msg.h"

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

int stun_parse(const uint8_t *buf, size_t len, stun_msg_t *m)
{
    if (buf == NULL || m == NULL || len < STUN_HDR_LEN)
        return NSBC_INVAL;
    memset(m, 0, sizeof(*m));
    m->type = rd16(buf);
    m->msg_len = rd16(buf + 2);
    m->cookie = ((uint32_t)buf[4] << 24) | ((uint32_t)buf[5] << 16) |
                ((uint32_t)buf[6] << 8) | buf[7];
    memcpy(m->tid, buf + 8, STUN_TID_LEN);
    /* 严格按 RFC5389 magic cookie 判定；RFC3489 旧客户端兼容（无 cookie）
     * 由 nat_ice 层在 agent 配置允许时回退处理。 */
    if (m->cookie != STUN_COOKIE)
        return NSBC_PROTO;
    /* RFC 5389 §6：消息长度必须为 4 的倍数（包含 TLV padding） */
    if ((m->msg_len & 3u) != 0)
        return NSBC_PROTO;
    if ((size_t)m->msg_len + STUN_HDR_LEN > len)
        return NSBC_PROTO; /* 截断（RFC5389：忽略多余尾部） */
    m->attrs = buf + STUN_HDR_LEN;
    m->attrs_len = m->msg_len;
    return NSBC_OK;
}

int stun_method(const stun_msg_t *m)
{
    /* 方法位 0..3 / 5..7 / 9..11 折叠（RFC5389 §6） */
    if (m == NULL)
        return -1;
    return (int)((m->type & 0x000fu) | ((m->type & 0x00e0u) >> 1) |
                 ((m->type & 0x0e00u) >> 2));
}

int stun_class(const stun_msg_t *m)
{
    /* 类位 C0=bit4，C1=bit8（RFC5389 §6） */
    if (m == NULL)
        return -1;
    return (int)(((m->type >> 4) & 0x1u) | (((m->type >> 8) & 0x1u) << 1));
}

/* 读取偏移 hdr_off 处的属性头并校验 value 长度不越界；成功返回 1 并填 *a */
static int stun_read_attr_at(const stun_msg_t *m, size_t hdr_off, stun_attr_t *a)
{
    uint16_t len;
    if (hdr_off + STUN_ATTR_HDR_LEN > m->attrs_len)
        return 0;
    len = rd16(m->attrs + hdr_off + 2);
    /* 值区间 [hdr_off+4, hdr_off+4+len) 必须完整落在 m->attrs_len 内 */
    if ((size_t)len > m->attrs_len - hdr_off - STUN_ATTR_HDR_LEN)
        return 0;
    a->type = rd16(m->attrs + hdr_off);
    a->len = len;
    a->v = m->attrs + hdr_off + STUN_ATTR_HDR_LEN;
    return 1;
}

int stun_attr_first(const stun_msg_t *m, stun_attr_t *a)
{
    if (m == NULL || a == NULL || m->attrs == NULL ||
        m->attrs_len < STUN_ATTR_HDR_LEN)
        return 0;
    return stun_read_attr_at(m, 0, a);
}

int stun_attr_next(const stun_msg_t *m, stun_attr_t *a)
{
    size_t cur_off, step, next_off;
    if (m == NULL || a == NULL || a->v == NULL || m->attrs == NULL)
        return 0;
    if (a->v < m->attrs + STUN_ATTR_HDR_LEN || a->v > m->attrs + m->attrs_len)
        return 0;
    cur_off = (size_t)(a->v - m->attrs);
    /* 校验当前属性自身长度仍在报文内，防外部传入伪造的 a->len */
    if ((size_t)a->len > m->attrs_len - cur_off)
        return 0;
    step = STUN_ATTR_HDR_LEN + a->len;
    step = (step + 3u) & ~(size_t)3; /* 属性 4B 对齐填充 */
    next_off = (cur_off - STUN_ATTR_HDR_LEN) + step;
    return stun_read_attr_at(m, next_off, a);
}

int stun_attr_find(const stun_msg_t *m, uint16_t type, stun_attr_t *out)
{
    stun_attr_t a;
    if (out == NULL || !stun_attr_first(m, &a))
        return 0;
    do {
        if (a.type == type) {
            *out = a;
            return 1;
        }
    } while (stun_attr_next(m, &a));
    return 0;
}

int stun_xor_addr(const stun_attr_t *a, int *family, uint8_t *addr, size_t addr_cap, uint16_t *port)
{
    if (a == NULL || a->v == NULL || a->len < 8 || addr == NULL)
        return NSBC_INVAL;
    /* TODO：family(0x01 v4/0x02 v6)，port XOR cookie 高16，
     * addr XOR magic+TID；当前仅校验不取值。 */
    (void)family;
    (void)addr_cap;
    (void)port;
    return NSBC_NOTSUP;
}

int stun_build_binding_req(uint8_t *buf, size_t cap,
                           const uint8_t tid[STUN_TID_LEN],
                           size_t *out_len)
{
    if (buf == NULL || tid == NULL || out_len == NULL ||
        cap < STUN_HDR_LEN)
        return NSBC_INVAL;
    memset(buf, 0, STUN_HDR_LEN);
    buf[0] = 0x00;
    buf[1] = 0x01; /* Binding Request */
    /* len=0 */
    buf[4] = 0x21; buf[5] = 0x12; buf[6] = 0xa4; buf[7] = 0x42;
    memcpy(buf + 8, tid, STUN_TID_LEN);
    *out_len = STUN_HDR_LEN;
    return NSBC_OK;
}

int stun_append_auth(uint8_t *buf, size_t cap, size_t *len_io, const char *user, const char *realm, const uint8_t *key, size_t key_len)
{
    if (buf == NULL || len_io == NULL || key == NULL)
        return NSBC_INVAL;
    (void)cap;
    (void)user;
    (void)realm;
    (void)key_len;
    /* TODO（完整性批）：USERNAME/REALM/NONCE + MI HMAC-SHA1（摘要在
     * FINGERPRINT 之前，长度字段随之回填），末尾 FINGERPRINT CRC32。 */
    return NSBC_NOTSUP;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
