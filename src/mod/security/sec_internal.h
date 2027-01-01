#ifndef NSBC_SEC_INTERNAL_H
#define NSBC_SEC_INTERNAL_H

/* Security 模块内部共享声明（仅限 src/mod/security/{security,sec_*}.c 使用，不暴露至 src/include/） */

#include "security.h"
#include "cmd_registry.h"
#include <arpa/inet.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

struct nsbc_ctx;

/* ban_reason 位掩码 */
#define BAN_REASON_INV_FLOOD  0x01
#define BAN_REASON_AUTH_FAIL  0x02
#define BAN_REASON_REG_REQ    0x04
#define BAN_REASON_INV_REQ    0x08
#define BAN_REASON_MANUAL     0x10
#define BAN_REASON_ALL        0x1F

/* 静态黑/白名单容量常量与结构 */
#define BL_CIDR_MAX     16384
#define BL_UA_MAX       128
#define BL_PREFIX_MAX   128
#define BL_VAL_MAX      128
#define BL_COMMENT_MAX  64

#define BL_KIND_DENY    0
#define BL_KIND_ALLOW   1

typedef struct {
    int      family;                    /* AF_INET / AF_INET6 */
    uint32_t net[4];                    /* 网络地址（host 序 4 字） */
    int      prefix;                    /* 0..32（v4）/ 0..128（v6） */
    uint8_t  enabled;
    char     value[BL_VAL_MAX];         /* 原始 CIDR 串（OAM 展示/日志） */
    char     comment[BL_COMMENT_MAX];
} bl_cidr_t;

typedef struct {
    char     pattern[BL_VAL_MAX];       /* 大小写不敏感子串 */
    uint8_t  enabled;
    char     comment[BL_COMMENT_MAX];
} bl_ua_t;

typedef struct {
    char     prefix[BL_VAL_MAX];        /* 如 "100*" / "900" / "*" */
    uint8_t  enabled;
    char     comment[BL_COMMENT_MAX];
} bl_prefix_t;

typedef struct {
    bl_cidr_t *ptrs[BL_CIDR_MAX];
    int        n;
} bl_prefix_bucket_t;

typedef struct {
    bl_prefix_bucket_t v4[33];
    bl_prefix_bucket_t v6[129];
    int                n_total;
} bl_fast_index_t;

/* 动态封禁哈希表节点（定义于 sec_fail2ban.c） */
typedef struct ban_ent {
    char ip[INET6_ADDRSTRLEN];
    int  fails;
    int  reqs;
    int  inv_req;
    int  inv_count;
    uint64_t win_start;
    uint64_t ban_until;
    uint64_t last_act;
    uint64_t last_ok;
    int  strikes;
    int  ban_reason;
    struct ban_ent *next;
} ban_ent_t;

/* 手动封禁/改期后同步无锁 fast 表（调用方须持 g_ban_lock） */
void sec__ban_entry_sync_fast_locked(const ban_ent_t *e);

#define BAN_HASH_BUCKETS 256
#define BAN_MAX_ENTRIES  4096
#define BAN_TRUST_AFTER_OK_MS 300000u

/* ---- security.c 持有的模块内共享状态 ---- */
extern security_cfg_t   g_sec_cfg;
extern char             g_sec_yaml_path[PATH_MAX];

extern bl_cidr_t        g_sec_deny_cidr[BL_CIDR_MAX];
extern int              g_sec_deny_cidr_n;
extern bl_ua_t          g_sec_deny_ua[BL_UA_MAX];
extern int              g_sec_deny_ua_n;
extern bl_prefix_t      g_sec_deny_called[BL_PREFIX_MAX];
extern int              g_sec_deny_called_n;
extern bl_prefix_t      g_sec_deny_caller[BL_PREFIX_MAX];
extern int              g_sec_deny_caller_n;

extern bl_cidr_t        g_sec_allow_cidr[BL_CIDR_MAX];
extern int              g_sec_allow_cidr_n;
extern bl_ua_t          g_sec_allow_ua[BL_UA_MAX];
extern int              g_sec_allow_ua_n;
extern bl_prefix_t      g_sec_allow_called[BL_PREFIX_MAX];
extern int              g_sec_allow_called_n;
extern bl_prefix_t      g_sec_allow_caller[BL_PREFIX_MAX];
extern int              g_sec_allow_caller_n;

extern pthread_rwlock_t g_sec_bl_rwlock;
extern int              g_sec_fence_mode;
extern uint32_t         g_sec_method_blocked;

extern bl_fast_index_t  g_sec_deny_index;
extern bl_fast_index_t  g_sec_allow_index;

/* ---- sec_fail2ban.c 持有的封禁表共享状态（供 sec_oam.c 运维命令读写） ---- */
extern pthread_mutex_t  g_sec_ban_lock;
extern ban_ent_t       *g_sec_ban_tab[BAN_HASH_BUCKETS];
extern int              g_sec_ban_count;

/* ---- security.c 内部辅助原语 ---- */
int  sec__ipv4_to_uint32(const char *ip_str, uint32_t *out);
void sec__sa_to_ip_str(const nsbc_sa_t *sa, char *out, size_t outsz);
int  sec__bl_parse_cidr(const char *str, int *out_fam, uint32_t net[4], int *out_prefix);
int  sec__bl_index_find_v4(const bl_fast_index_t *idx, uint32_t ip_host);
int  sec__bl_index_find_v6(const bl_fast_index_t *idx, const uint32_t ip_host[4]);
void sec__bl_rebuild_indexes_locked(void);

/* ---- sec_yaml.c 内部接口 ---- */
int  sec__cfg_save_yaml(void);
void sec__bl_seed_from_cfg(void);

/* ---- sec_fail2ban.c 内部接口 ---- */
unsigned sec__ban_hash(const char *s);
uint32_t sec__ban_duration_for_strikes(uint32_t base_s, int strikes, uint32_t max_s);
int      sec__ban_is_private_ip(const char *ip_str);
int      sec__ban_is_banned(const char *ip, int allow_reasons);
int      sec__ban_note_fail(const char *ip);
int      sec__ban_note_reg_req(const char *ip);
int      sec__ban_note_inv_count(const char *ip);
void     sec__ban_clear_counts(const char *ip);
void     sec__ban_note_success(const char *ip);
void     sec__ban_clear_all(void);
int      sec__ip_in_allowlist(const char *ip_str);
int      sec__ip_in_deny_cidr(const char *ip_str);

/* ---- sec_oam.c 内部接口 ---- */
void sec__register_oam_cmds(cmd_reg_t *creg, struct nsbc_ctx *ctx);
void sec__unregister_oam_cmds(cmd_reg_t *creg);

#endif /* NSBC_SEC_INTERNAL_H */
