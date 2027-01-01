/*
 * NSBC Security — Web JSON 规则热加载与 YAML 持久化（从 security.c 拆出）
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "sec_internal.h"
#include "log.h"
#include <cjson/cJSON.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* 模块内共享全局与内部原语短名映射（仅限 src/mod/security/ 编译单元内） */
#define g_cfg                     g_sec_cfg
#define g_yaml_path               g_sec_yaml_path
#define g_deny_cidr               g_sec_deny_cidr
#define g_deny_cidr_n             g_sec_deny_cidr_n
#define g_deny_ua                 g_sec_deny_ua
#define g_deny_ua_n               g_sec_deny_ua_n
#define g_deny_called             g_sec_deny_called
#define g_deny_called_n           g_sec_deny_called_n
#define g_deny_caller             g_sec_deny_caller
#define g_deny_caller_n           g_sec_deny_caller_n
#define g_allow_cidr              g_sec_allow_cidr
#define g_allow_cidr_n            g_sec_allow_cidr_n
#define g_allow_ua                g_sec_allow_ua
#define g_allow_ua_n              g_sec_allow_ua_n
#define g_allow_called            g_sec_allow_called
#define g_allow_called_n          g_sec_allow_called_n
#define g_allow_caller            g_sec_allow_caller
#define g_allow_caller_n          g_sec_allow_caller_n
#define g_bl_rwlock               g_sec_bl_rwlock
#define g_fence_mode              g_sec_fence_mode
#define g_method_blocked          g_sec_method_blocked
#define g_deny_index              g_sec_deny_index
#define g_allow_index             g_sec_allow_index
#define g_ban_lock                g_sec_ban_lock
#define g_ban_tab                 g_sec_ban_tab
#define g_ban_count               g_sec_ban_count
#define ipv4_to_uint32            sec__ipv4_to_uint32
#define sa_to_ip_str              sec__sa_to_ip_str
#define bl_parse_cidr             sec__bl_parse_cidr
#define bl_index_find_v4          sec__bl_index_find_v4
#define bl_index_find_v6          sec__bl_index_find_v6
#define bl_rebuild_indexes_locked sec__bl_rebuild_indexes_locked
#define security_cfg_save_yaml    sec__cfg_save_yaml
#define bl_seed_from_cfg          sec__bl_seed_from_cfg
#define ban_hash                  sec__ban_hash
#define ban_duration_for_strikes  sec__ban_duration_for_strikes
#define ban_is_private_ip         sec__ban_is_private_ip
#define ban_is_banned             sec__ban_is_banned
#define ban_note_fail             sec__ban_note_fail
#define ban_note_reg_req          sec__ban_note_reg_req
#define ban_note_inv_count        sec__ban_note_inv_count
#define ban_clear_counts          sec__ban_clear_counts
#define ban_note_success          sec__ban_note_success
#define ban_clear_all             sec__ban_clear_all
#define ip_in_allowlist           sec__ip_in_allowlist
#define ip_in_deny_cidr           sec__ip_in_deny_cidr

/* ==================================================================
 * REQ-EXT-API-005: Web → C YAML 持久化闭环
 *
 *   Web UI 改 Auto-Ban / fence / ratelimit → DB security_config 表
 *   → spawn_push(Kind::SecurityBlacklist) → JSON 带顶级字段
 *   → security.blacklist.reload <json> → C 内存 g_cfg.* 立即生效 ✅
 *   → security_cfg_save_yaml() → 原子写回 conf/nsbc.yaml ✅
 *                                  重启 nsbcd 也不丢 ✅
 *
 * save_yaml 策略（纯 C，零新依赖）：
 *   1) 读整个 yaml 到堆 buffer
 *   2) 找到 `security:` 顶层段落（以"security:"开头的缩进=0 的行）
 *   3) 在段落内逐 key 更新；不存在的 key 在段落末尾追加（缩进 2 空格）
 *      负责的 key：auto_ban, authfail_threshold, authfail_window_s,
 *      ban_duration_s, ratelimit_regs, ratelimit_window_s,
 *      ratelimit_invites, ratelimit_invites_active,
 *      fence_mode (0/1), method_blocked (uint32 hex)
 *   4) 原文件里 security.* 其他 key（block_on_register 等）原样保留
 *   5) tmp 文件写 → chmod 同原文件 → rename 原子替换
 *
 * 幂等安全：多次 reload 只更新我们负责的 key，不碰其他段落。
 * 非致命：yaml 不可写 / 路径没注入 → 仅 WARN log，reload 仍然成功。
 * ==================================================================*/
void security_set_yaml_path(const char *path)
{
    if (!path || !path[0]) return;
    snprintf(g_yaml_path, sizeof(g_yaml_path), "%s", path);
    log_info("security", "yaml path set: %s", g_yaml_path);
}

/* 辅助：在 YAML security: 段内按 key 替换一行值。
 * - 仅处理顶级段 "security:" 下的 2 空格缩进子 key
 * - 遇到下一个顶级段时自动停止（不会跳到 server/media 等其他段）
 * - valfmt 必须自带 \n（调用点格式统一为 "  key: value\n"）
 * - 扩展分支用独立 realloc + 后搜索，完全切断 GCC 对 *buf 派生指针的 use-after-free 跟踪
 * 返回 1=替换成功 / 0=未找到 / -1=错误 */
static int yaml_replace_key(char **buf, size_t *bufsz,
                            const char *key, const char *valfmt, ...)
{
    va_list ap;
    va_start(ap, valfmt);
    char want_line[512];
    int vret = vsnprintf(want_line, sizeof(want_line), valfmt, ap);
    va_end(ap);
    if (vret < 0 || (size_t)vret >= sizeof(want_line)) {
        return -1;
    }

    size_t klen = strlen(key);
    /* 构造精确 key 前缀 "  key:" 用于搜索 */
    char kprefix[64];
    int kpret = snprintf(kprefix, sizeof(kprefix), "  %s:", key);
    if (kpret <= 0 || (size_t)kpret >= sizeof(kprefix)) return -1;

    char *line = *buf;
    int in_security = 0;

    while (line && *line) {
        /* 顶级段检测：行首非空白、非注释 */
        if (line[0] != ' ' && line[0] != '\t' && line[0] != '#') {
            if (strncmp(line, "security:", 9) == 0) {
                in_security = 1;
            } else if (in_security) {
                break;
            }
        }

        if (in_security
            && strncmp(line, "  ", 2) == 0
            && strncmp(line + 2, key, klen) == 0
            && line[2 + klen] == ':') {

            char *eol = strchr(line, '\n');
            size_t old_len = eol ? (size_t)(eol - line + 1) : strlen(line);
            size_t new_len = strlen(want_line);

            if (new_len <= old_len) {
                /* 收缩分支 —— 无 realloc，保持原样 */
                memmove(line, want_line, new_len);
                for (size_t i = new_len; i < old_len - 1; ++i) line[i] = ' ';
                line[old_len - 1] = '\n';
                if (!eol) line[old_len] = '\0';
            } else {
                /* ==== 扩展分支 ====
                 * 先保存纯值字节偏移与尾部长度，realloc 后只按偏移 memmove/memcpy，
                 * 既不触发 GCC -Wuse-after-free，也不会误用 memmem 命中其他段同名 key。 */
                size_t line_off = (size_t)(line - *buf);
                size_t tail_bytes = strlen(line + old_len) + 1;
                size_t needed = *bufsz + new_len - old_len;
                char *newbuf = realloc(*buf, needed);
                if (!newbuf) return -1;
                *buf = newbuf;
                *bufsz = needed;

                memmove(*buf + line_off + new_len, *buf + line_off + old_len,
                        tail_bytes);
                memcpy(*buf + line_off, want_line, new_len);
            }
            return 1;
        }

        char *eol = strchr(line, '\n');
        if (!eol) break;
        line = eol + 1;
    }
    return 0;
}

/* 在 "security:" 行之后插入新键（key 不存在时持久化，保证重启后不丢 fence_mode 等配置） */
static int yaml_append_sec_key(char **buf, size_t *bufsz, const char *valfmt, ...)
{
    va_list ap;
    va_start(ap, valfmt);
    char want_line[512];
    int vret = vsnprintf(want_line, sizeof(want_line), valfmt, ap);
    va_end(ap);
    if (vret < 0 || (size_t)vret >= sizeof(want_line)) return -1;
    size_t new_len = (size_t)vret;   /* valfmt 自带 '\n' */

    const char *s = *buf;
    const char *end = s + strlen(s);
    size_t ins = 0;
    int found = 0, need_nl = 0;
    while (s < end) {
        const char *nl = memchr(s, '\n', (size_t)(end - s));
        const char *line_end = nl ? nl : end;
        size_t llen = (size_t)(line_end - s);
        if (llen >= 9 && s[0] != ' ' && s[0] != '\t' &&
            memcmp(s, "security:", 9) == 0 &&
            (llen == 9 || s[9] == ' ' || s[9] == '\t' || s[9] == '#' || s[9] == '\r')) {
            if (nl) {
                ins = (size_t)(line_end - *buf) + 1;   /* 插在 security: 行的 '\n' 之后 */
            } else {
                /* security: 位于 EOF 且无换行：插到行尾（剔除尾部 \r）后自行补 '\n' */
                size_t tail_len = llen;
                while (tail_len > 0 && s[tail_len - 1] == '\r') --tail_len;
                ins = (size_t)(s - *buf) + tail_len;
                need_nl = 1;
            }
            found = 1;
            break;
        }
        if (!nl) break;
        s = nl + 1;
    }
    if (!found) return 0;   /* 无 security 段则不强加（保持 0 未写入语义） */
    size_t extra = (size_t)need_nl + new_len;
    size_t cur_len = strlen(*buf);
    if (cur_len + extra + 1 > *bufsz) {
        size_t needed = cur_len + extra + 256;
        char *nb = realloc(*buf, needed);
        if (!nb) return -1;
        *buf = nb;
        *bufsz = needed;
    }
    memmove(*buf + ins + extra, *buf + ins, cur_len - ins + 1);
    size_t pos = ins;
    if (need_nl) (*buf)[pos++] = '\n';
    memcpy(*buf + pos, want_line, new_len);
    return 1;
}

/* REQ-EXT-API-005: 原子写回 YAML security.段落。
 * 返回 0=成功 / -1=非致命错误（调用方按 WARN 处理）。 */
int security_cfg_save_yaml(void)
{
    if (!g_yaml_path[0]) {
        /* 路径未注入（比如 main 直接二进制没调 security_set_yaml_path） */
        return -1;
    }

    /* 1) 读原文件 */
    FILE *fp = fopen(g_yaml_path, "r");
    if (!fp) {
        log_warn("security", "yaml save: cannot open %s (%s)",
                 g_yaml_path, strerror(errno));
        return -1;
    }
    if (fseek(fp, 0, SEEK_END) != 0) { fclose(fp); return -1; }
    long fsize = ftell(fp);
    if (fsize < 0) { fclose(fp); return -1; }
    rewind(fp);

    size_t bufsz = (size_t)fsize + 8192; /* 留追加空间 */
    char *buf = malloc(bufsz);
    if (!buf) { fclose(fp); return -1; }
    size_t got = fread(buf, 1, (size_t)fsize, fp);
    buf[got] = '\0';

    /* 存原文件权限（tmp 继承） */
    struct stat st = {0};
    int orig_mode = 0644;
    if (stat(g_yaml_path, &st) == 0) orig_mode = st.st_mode & 07777;
    fclose(fp);

    /* 2) 在 buf 末尾追加 \n（防末尾没换行） */
    if (got > 0 && buf[got - 1] != '\n') {
        if (got + 1 >= bufsz) {
            char *nb = realloc(buf, bufsz + 1024);
            if (!nb) { free(buf); return -1; }
            buf = nb; bufsz += 1024;
        }
        buf[got++] = '\n';
        buf[got] = '\0';
    }

    /* 3) 逐 key 更新 */
    #define REPLACE_OR_APPEND(key, ...) do { \
        int did = yaml_replace_key(&buf, &bufsz, key, __VA_ARGS__); \
        if (did < 0) { free(buf); return -1; } \
        if (did == 0 && yaml_append_sec_key(&buf, &bufsz, __VA_ARGS__) < 0) { free(buf); return -1; } \
    } while (0)
    /* ==== 只持久化安全行为参数（fail2ban 五维），不回写 ratelimit ====
     *
     * ratelimit_* 是运行时调优旋钮（注册/INVITE 速率限制），属于压测/运维
     * 场景下动态调节的参数，由 DB security_config 表作为 authoritative
     * 源。每次 fence reload 调 security_cfg_save_yaml() 时**不应该**
     * 把 DB 默认值覆盖回用户手动 sed 改过的 yaml。
     *
     * 如果用户确实需要 yaml 方式持久化 ratelimit，直接写 security 段
     * 下的 ratelimit_* 键即可（YAML 解析器会加载），reload 不会覆盖。
     */
    REPLACE_OR_APPEND("auto_ban",                 "  auto_ban: %s\n",
                      g_cfg.auto_ban ? "true" : "false");
    REPLACE_OR_APPEND("authfail_threshold",      "  authfail_threshold: %d\n",
                      g_cfg.authfail_threshold);
    REPLACE_OR_APPEND("authfail_window_s",       "  authfail_window_s: %d\n",
                      g_cfg.authfail_window_s);
    REPLACE_OR_APPEND("ban_duration_s",           "  ban_duration_s: %d\n",
                      g_cfg.ban_duration_s);
    /* ratelimit_regs / ratelimit_window_s / ratelimit_invites /
     * ratelimit_invites_active —— 跳过，不写回 yaml，DB security_config 为准 */

    /* fence_mode / method_blocked —— 可能在 security 段也可能没有
     * （硬编码默认值没写进 yaml），用 atomic 当前值 */
    int fm = __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED);
    uint32_t mb = __atomic_load_n(&g_method_blocked, __ATOMIC_RELAXED);
    REPLACE_OR_APPEND("fence_mode",     "  fence_mode: %d\n", fm);
    REPLACE_OR_APPEND("method_blocked", "  method_blocked: 0x%x\n", mb);
    #undef REPLACE_OR_APPEND

    /* 4) 原子写 tmp → chmod → rename */
    char tmppath[PATH_MAX + 16];
    snprintf(tmppath, sizeof(tmppath), "%s.tmp.%u",
             g_yaml_path, (unsigned)getpid());
    fp = fopen(tmppath, "w");
    if (!fp) {
        log_warn("security", "yaml save: cannot create %s (%s)",
                 tmppath, strerror(errno));
        free(buf); return -1;
    }
    size_t out = fwrite(buf, 1, strlen(buf), fp);
    fclose(fp);
    free(buf);
    if (out == 0) { unlink(tmppath); return -1; }
    if (chmod(tmppath, orig_mode) != 0) { unlink(tmppath); return -1; }
    if (rename(tmppath, g_yaml_path) != 0) {
        log_warn("security", "yaml save: rename failed %s → %s (%s)",
                 tmppath, g_yaml_path, strerror(errno));
        unlink(tmppath);
        return -1;
    }
    log_info("security", "yaml saved: %s (auto_ban=%d thr=%d win=%ds ban=%ds rl_regs=%d rl_win=%ds)",
             g_yaml_path, g_cfg.auto_ban, g_cfg.authfail_threshold,
             g_cfg.authfail_window_s, g_cfg.ban_duration_s,
             g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s);
    return 0;
}

/* === Web 推送全量替换（文档 §1/§7 + NIP Phase 5） ===
 * JSON schema：
 *   数组模式（兼容）：[{"type","kind"(deny/allow,默认deny),"value","comment","enabled"}, ...]
 *   对象模式（扩展）：{"fence_mode":0|1,"method_blocked":位图数字,
 *                     "rules":[...上面数组...]}
 * 单条非法跳过（不阻断整体）；deny/allow 各表独立；fence_mode/method_blocked
 * 独立 atomic store（整次 reload 完成后再原子换，避免中间态）。 */
int security_blacklist_reload_json(const char *json, char *out_err,
                                   size_t err_sz)
{
    if (out_err && err_sz) out_err[0] = '\0';
    if (!json || !json[0]) {
        if (out_err) snprintf(out_err, err_sz, "empty json");
        return NSBC_ERR;
    }

    cJSON *root = cJSON_Parse(json);
    if (!root) {
        if (out_err) snprintf(out_err, err_sz, "invalid json");
        return NSBC_ERR;
    }

    /* ★ R1 P0: calloc 堆分配 — BL_CIDR_MAX=16384 时 2 × 16384 × 224B ≈ 7MB，
     * Linux 默认 8MB 线程栈会爆。改为堆上，用完即 free。
     * 单 reload 独占调用，堆上临时分配一次不影响热路径。 */
    bl_cidr_t  *n_dc  = calloc(BL_CIDR_MAX, sizeof(*n_dc));
    bl_ua_t    *n_du  = calloc(BL_UA_MAX,   sizeof(*n_du));
    bl_prefix_t *n_dc2 = calloc(BL_PREFIX_MAX, sizeof(*n_dc2));
    bl_prefix_t *n_dcr = calloc(BL_PREFIX_MAX, sizeof(*n_dcr));
    bl_cidr_t  *n_ac  = calloc(BL_CIDR_MAX, sizeof(*n_ac));
    bl_ua_t    *n_au  = calloc(BL_UA_MAX,   sizeof(*n_au));
    bl_prefix_t *n_ac2 = calloc(BL_PREFIX_MAX, sizeof(*n_ac2));
    bl_prefix_t *n_acr = calloc(BL_PREFIX_MAX, sizeof(*n_acr));
    if (!n_dc || !n_ac || !n_du || !n_au || !n_dc2 || !n_dcr || !n_ac2 || !n_acr) {
        free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
        free(n_ac); free(n_au); free(n_ac2); free(n_acr);
        cJSON_Delete(root);
        if (out_err) snprintf(out_err, err_sz, "oom");
        return NSBC_ERR;
    }
    int ndc = 0, ndu = 0, ndc2 = 0, ndcr = 0;
    int nac = 0, nau = 0, nac2 = 0, nacr = 0;
    int skipped = 0;

    /* 顶级 fence_mode / method_blocked —— 对象模式 */
    int new_fence_mode = -1;         /* -1=不更新 */
    uint32_t new_method_blocked = 0xffffffffu;  /* 哨兵=不更新 */
    int new_auto_ban = -1;
    int new_authfail_threshold = -1;
    int new_authfail_window_s = -1;
    int new_ban_duration_s = -1;
    int new_ratelimit_regs = -1;
    int new_ratelimit_window_s = -1;
    int new_ratelimit_invites = -1;
    int new_ratelimit_invites_active = -1;

    cJSON *arr = NULL;
    if (cJSON_IsArray(root)) {
        arr = root;
    } else if (cJSON_IsObject(root)) {
        cJSON *jm = cJSON_GetObjectItem(root, "rules");
        if (cJSON_IsArray(jm)) arr = jm;
        cJSON *jf = cJSON_GetObjectItem(root, "fence_mode");
        if (cJSON_IsNumber(jf)) new_fence_mode = jf->valueint ? 1 : 0;
        cJSON *jmb = cJSON_GetObjectItem(root, "method_blocked");
        if (cJSON_IsNumber(jmb)) new_method_blocked = (uint32_t)jmb->valueint;

        /* fail2ban 五维（顶级 JSON 可选字段，缺省不更新） */
        cJSON *jab = cJSON_GetObjectItem(root, "auto_ban");
        /* Web 下发的是 JSON number 0/1（Rust i64），不是 bool；
         * 只认 bool 会让面板上的 auto_ban 开关永远不生效，这里两种都接受。 */
        if (cJSON_IsBool(jab)) new_auto_ban = cJSON_IsTrue(jab) ? 1 : 0;
        else if (cJSON_IsNumber(jab)) new_auto_ban = jab->valueint ? 1 : 0;
        cJSON *jat = cJSON_GetObjectItem(root, "authfail_threshold");
        if (cJSON_IsNumber(jat) && jat->valueint >= 1 && jat->valueint <= 1000)
            new_authfail_threshold = jat->valueint;
        cJSON *jaw = cJSON_GetObjectItem(root, "authfail_window_s");
        if (cJSON_IsNumber(jaw) && jaw->valueint >= 1 && jaw->valueint <= 86400)
            new_authfail_window_s = jaw->valueint;
        cJSON *jbd = cJSON_GetObjectItem(root, "ban_duration_s");
        if (cJSON_IsNumber(jbd) && jbd->valueint >= 1 && jbd->valueint <= 604800)
            new_ban_duration_s = jbd->valueint;
        cJSON *jrr = cJSON_GetObjectItem(root, "ratelimit_regs");
        /* 0 = 禁用 REGISTER 令牌桶; 1..100000 有效 CPS */
        if (cJSON_IsNumber(jrr) && jrr->valueint >= 0 && jrr->valueint <= 100000)
            new_ratelimit_regs = jrr->valueint;
        cJSON *jrw = cJSON_GetObjectItem(root, "ratelimit_window_s");
        if (cJSON_IsNumber(jrw) && jrw->valueint >= 1 && jrw->valueint <= 3600)
            new_ratelimit_window_s = jrw->valueint;
        cJSON *jri = cJSON_GetObjectItem(root, "ratelimit_invites");
        /* 0 = 禁用 INVITE 被动限频; 1..100000 有效阈值 */
        if (cJSON_IsNumber(jri) && jri->valueint >= 0 && jri->valueint <= 100000)
            new_ratelimit_invites = jri->valueint;
        cJSON *jria = cJSON_GetObjectItem(root, "ratelimit_invites_active");
        /* 0 = 禁用 INVITE 主动限频; 1..100000 有效 CPS */
        if (cJSON_IsNumber(jria) && jria->valueint >= 0 && jria->valueint <= 100000)
            new_ratelimit_invites_active = jria->valueint;
    }
    if (!arr) {
        cJSON_Delete(root);
        free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
        free(n_ac); free(n_au); free(n_ac2); free(n_acr);
        if (out_err) snprintf(out_err, err_sz, "json must be array or object with rules");
        return NSBC_ERR;
    }

    cJSON *it = NULL;
    cJSON_ArrayForEach(it, arr) {
        const char *type    = cJSON_GetStringValue(cJSON_GetObjectItem(it, "type"));
        const char *kind_s  = cJSON_GetStringValue(cJSON_GetObjectItem(it, "kind"));
        const char *value   = cJSON_GetStringValue(cJSON_GetObjectItem(it, "value"));
        const char *comment = cJSON_GetStringValue(cJSON_GetObjectItem(it, "comment"));
        cJSON *jen = cJSON_GetObjectItem(it, "enabled");
        int enabled = cJSON_IsBool(jen) ? (cJSON_IsTrue(jen) ? 1 : 0) : 1;

        int kind = BL_KIND_DENY;
        if (kind_s && strcmp(kind_s, "allow") == 0) kind = BL_KIND_ALLOW;

        if (!type || !value || !value[0]) { ++skipped; continue; }

        #define FILL_CIDR(arr, arr_n, CAP, type_str) do { \
            if ((arr_n) >= (CAP)) { ++skipped; break; } \
            bl_cidr_t *r = &(arr)[(arr_n)]; \
            if (bl_parse_cidr(value, &r->family, r->net, &r->prefix) != 0) { \
                log_warn("security", "fence reload: invalid %s '%s' skipped", type_str, value); \
                ++skipped; break; \
            } \
            r->enabled = (uint8_t)enabled; \
            snprintf(r->value, sizeof(r->value), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            ++(arr_n); \
        } while (0)

        #define FILL_UA(arr, arr_n, CAP, type_str) do { \
            size_t vl = strlen(value); \
            if (vl == 0 || vl > BL_VAL_MAX || (arr_n) >= (CAP)) { ++skipped; break; } \
            bl_ua_t *r = &(arr)[(arr_n)]; \
            snprintf(r->pattern, sizeof(r->pattern), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            r->enabled = (uint8_t)enabled; \
            ++(arr_n); \
        } while (0)

        #define FILL_PREFIX(arr, arr_n, CAP, type_str) do { \
            size_t vl = strlen(value); \
            if (vl == 0 || vl > BL_VAL_MAX || (arr_n) >= (CAP)) { ++skipped; break; } \
            bl_prefix_t *r = &(arr)[(arr_n)]; \
            snprintf(r->prefix, sizeof(r->prefix), "%s", value); \
            snprintf(r->comment, sizeof(r->comment), "%s", comment ? comment : ""); \
            r->enabled = (uint8_t)enabled; \
            ++(arr_n); \
        } while (0)

        if (strcmp(type, "ip_cidr") == 0) {
            if (kind == BL_KIND_DENY) FILL_CIDR(n_dc, ndc, BL_CIDR_MAX, "cidr");
            else FILL_CIDR(n_ac, nac, BL_CIDR_MAX, "cidr");
        } else if (strcmp(type, "ua") == 0) {
            if (kind == BL_KIND_DENY) FILL_UA(n_du, ndu, BL_UA_MAX, "ua");
            else FILL_UA(n_au, nau, BL_UA_MAX, "ua");
        } else if (strcmp(type, "called_prefix") == 0) {
            if (kind == BL_KIND_DENY) FILL_PREFIX(n_dc2, ndc2, BL_PREFIX_MAX, "called_prefix");
            else FILL_PREFIX(n_ac2, nac2, BL_PREFIX_MAX, "called_prefix");
        } else if (strcmp(type, "caller_prefix") == 0) {
            if (kind == BL_KIND_DENY) FILL_PREFIX(n_dcr, ndcr, BL_PREFIX_MAX, "caller_prefix");
            else FILL_PREFIX(n_acr, nacr, BL_PREFIX_MAX, "caller_prefix");
        } else {
            log_warn("security", "fence reload: unknown type '%s' skipped", type);
            ++skipped;
        }
    }
    cJSON_Delete(root);

    pthread_rwlock_wrlock(&g_bl_rwlock);
    memcpy(g_deny_cidr, n_dc, sizeof(g_deny_cidr));
    g_deny_cidr_n = ndc;
    memcpy(g_deny_ua, n_du, sizeof(g_deny_ua));
    g_deny_ua_n = ndu;
    memcpy(g_deny_called, n_dc2, sizeof(g_deny_called));
    g_deny_called_n = ndc2;
    memcpy(g_deny_caller, n_dcr, sizeof(g_deny_caller));
    g_deny_caller_n = ndcr;
    memcpy(g_allow_cidr, n_ac, sizeof(g_allow_cidr));
    g_allow_cidr_n = nac;
    memcpy(g_allow_ua, n_au, sizeof(g_allow_ua));
    g_allow_ua_n = nau;
    memcpy(g_allow_called, n_ac2, sizeof(g_allow_called));
    g_allow_called_n = nac2;
    memcpy(g_allow_caller, n_acr, sizeof(g_allow_caller));
    g_allow_caller_n = nacr;
    /* ★ REQ-PERF-CIDR-001：CIDR 快索引重建 — memcpy 完原数组立即构建，
     * 持 wrlock 期间热路径 rdlock 阻塞，构建完 unlock 后热路径直接读新索引 */
    bl_rebuild_indexes_locked();
    pthread_rwlock_unlock(&g_bl_rwlock);

    /* fence_mode / method_blocked 独立 atomic store（整次 reload 完成后） */
    if (new_fence_mode >= 0) __atomic_store_n(&g_fence_mode, new_fence_mode, __ATOMIC_RELAXED);
    if (new_method_blocked != 0xffffffffu) __atomic_store_n(&g_method_blocked, new_method_blocked, __ATOMIC_RELAXED);

    /* fail2ban 五维直接更新 g_cfg（热路径 ban_note_* 直接读，无锁） */
    if (new_auto_ban >= 0)               g_cfg.auto_ban = new_auto_ban;
    if (new_authfail_threshold >= 0)     g_cfg.authfail_threshold = new_authfail_threshold;
    if (new_authfail_window_s >= 0)      g_cfg.authfail_window_s = new_authfail_window_s;
    if (new_ban_duration_s >= 0)         g_cfg.ban_duration_s = new_ban_duration_s;
    if (new_ratelimit_regs >= 0)         g_cfg.ratelimit_regs = new_ratelimit_regs;
    if (new_ratelimit_window_s >= 0)     g_cfg.ratelimit_window_s = new_ratelimit_window_s;
    if (new_ratelimit_invites >= 0)     g_cfg.ratelimit_invites = new_ratelimit_invites;
    if (new_ratelimit_invites_active >= 0) g_cfg.ratelimit_invites_active = new_ratelimit_invites_active;

    log_notice("security",
               "fence reload: deny(cidr=%d ua=%d called=%d caller=%d) "
               "allow(cidr=%d ua=%d called=%d caller=%d) fence=%d mblk=0x%x "
               "auto_ban=%d thr=%d win=%ds ban=%ds rl_regs=%d rl_win=%ds "
               "skipped=%d (db authoritative)",
               ndc, ndu, ndc2, ndcr, nac, nau, nac2, nacr,
               __atomic_load_n(&g_fence_mode, __ATOMIC_RELAXED),
               __atomic_load_n(&g_method_blocked, __ATOMIC_RELAXED),
               g_cfg.auto_ban, g_cfg.authfail_threshold, g_cfg.authfail_window_s,
               g_cfg.ban_duration_s, g_cfg.ratelimit_regs, g_cfg.ratelimit_window_s,
               skipped);

    /* REQ-EXT-API-005: 内存态已经生效 ✅；
     * 再原子写回 YAML —— 让 nsbcd 重启后仍然生效（持久化闭环）。
     * 非致命：yaml 不可写 → WARN 就行，reload 本身仍然成功。 */
    (void)security_cfg_save_yaml();

    free(n_dc); free(n_du); free(n_dc2); free(n_dcr);
    free(n_ac); free(n_au); free(n_ac2); free(n_acr);
    return NSBC_OK;

    #undef FILL_CIDR
    #undef FILL_UA
    #undef FILL_PREFIX
}

/* NIP 默认 UA 黑名单种子（文档 ua_black.txt，60+ 条）。
 * YAML 未配置 ua_blacklist 时自动加载，零配置可用。
 * 命中这些 UA 的设备一律静默丢弃（deny）。 */
static const char *const g_nip_default_ua_deny[] = {
    /* === NIP 核心扫描器 === */
    "friendly-scanner",   /* SIPVicious friendly scanner */
    "sipvicious",         /* SIPVicious svmap/svwar/svcrack/svbrute */
    "sipsak",             /* SIP Swiss Army Knife */
    "sip-scan",           /* sip-scan SIP port scanner */
    "siparmyknife",       /* Metasploit siparmyknife */
    "sipcli",             /* ser sipcli testing tool */
    "sipv",               /* SIPVicious v4 scanning */
    "sip-user-agent",     /* generic scan signature */
    "simpleSIP",          /* SimpleSIP scanner variant */
    "CSipSimple",         /* CSipSimple brute-force tool */
    "SIPUserAgent",       /* generic SIP scan UA */

    /* === 恶意/伪造 PBX 设备 UA === */
    "Cisco-SIPGateway",   /* forged Cisco gateway scanning */
    "Cisco-CUCM",         /* forged CUCM */
    "fpbx",               /* FreePBX scanning */
    "PolycomSoundPointIP",/* forged Polycom */
    "PolycomVVX",         /* forged Polycom */
    "tandberg",           /* forged Tandberg */
    "mitel",              /* forged Mitel */
    "communitgatepro",    /* forged CommuniGate */
    "zxmvc8900",          /* forged ZTE video conf */
    "zte",                /* forged ZTE */
    "avaya",              /* forged Avaya */
    "agfeo",              /* forged AGFEO */
    "telovoxpbx",         /* forged Telovox */
    "abto",               /* forged ABTO */
    "linksys",            /* forged Linksys */
    "kamailio",           /* forged Kamailio scanning */
    "sippy",              /* forged Sippy scanning */
    "mera",               /* forged MERA */
    "webitel",            /* forged Webitel */
    "technicolor",        /* forged Technicolor */
    "sphairon",           /* forged Sphairon */
    "smartswitch",        /* forged Smartswitch */
    "astpp",              /* forged ASTPP */
    "devolo",             /* forged Devolo */

    /* === 注册/密码爆破工具 === */
    "voxalot",            /* Voxalot SIP registration brute */
    "pplsip",             /* pplsip brute force */
    "3cxphonesystem",     /* 3CX brute variant */
    "mizuphone",          /* MizuPhone brute tool */
    "ozeki",              /* Ozeki brute variant */
    "iwar",               /* iWar brute-force scanner */
    "sundayddr",          /* Sundayddos SIP DoS tool */
    "independant",        /* Independent SIP scanner */
    "skipper",            /* Skipper SIP probe */
    "rv",                 /* generic SIP scan signature */
    "hello",              /* generic SIP probe hello */
    "voip",               /* generic SIP scan */
    "test agent",         /* generic scan */
    "vaxsipuseragent",    /* VaxSIPUserAgent brute */
    "vaxisipuseragent",   /* VaxIPUserAgent brute */
    "tramb2017",          /* Tramb2017 SIP flood */

    /* === 已知恶意伪装 === */
    "&",                  /* corrupted UA = SIP DRDoS */
    "zxcvfdf11",          /* known scanner signature */
    "fgfd",               /* known scanner signature */
    "97",                 /* known minimal UA scan */
    "ipbx-2.11.0",        /* forged IPBX flood */
    "VOS2009 V2.1.1.5",   /* forged VOS2009 */
    "NWS_SIP_v1.00",      /* NWS SIP scanner */
    "cisco",              /* catch-all: any forged Cisco */
    "pjsip",              /* catch-all: any pjsip-based scanner */
    "gulp",               /* Gulp SIP DoS */
    "sivus",              /* SIVuS scanner */
    "nxnxbxa",            /* known scanner */
    "tmd",                /* generic scan */
    "badua",              /* generic bad UA */

    NULL  /* sentinel */
};

/* YAML 种子加载（init 一次）：security.blacklist_cidrs /
 * security.ua_blacklist 逗号列表 → deny 表。YAML ua_blacklist 为空时
 * 自动追加 NIP 默认 60+ 条 UA 黑名单，零配置可用。
 * Web 推送到达后被 DB 全量替换（数据库为准，YAML/NIP 仅 fallback）。 */
void bl_seed_from_cfg(void)
{
    pthread_rwlock_wrlock(&g_bl_rwlock);
    g_deny_cidr_n = 0;  g_deny_ua_n = 0;
    g_deny_called_n = 0; g_deny_caller_n = 0;
    g_allow_cidr_n = 0; g_allow_ua_n = 0;
    g_allow_called_n = 0; g_allow_caller_n = 0;

    /* 1. YAML blacklist_cidrs → deny cidr */
    if (g_cfg.blacklist_cidrs[0]) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", g_cfg.blacklist_cidrs);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            if (g_deny_cidr_n >= BL_CIDR_MAX) break;
            bl_cidr_t *r = &g_deny_cidr[g_deny_cidr_n];
            if (bl_parse_cidr(tok, &r->family, r->net, &r->prefix) != 0) {
                log_warn("security",
                         "fence seed: invalid cidr '%s' skipped", tok);
                memset(r, 0, sizeof(*r));
                continue;
            }
            r->enabled = 1;
            snprintf(r->value, sizeof(r->value), "%s", tok);
            snprintf(r->comment, sizeof(r->comment), "yaml");
            ++g_deny_cidr_n;
        }
    }
    /* 2. YAML ua_blacklist → deny ua */
    int yaml_ua_n = 0;
    if (g_cfg.ua_blacklist[0]) {
        char buf[1024];
        snprintf(buf, sizeof(buf), "%s", g_cfg.ua_blacklist);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ",", &save); tok;
             tok = strtok_r(NULL, ",", &save)) {
            if (g_deny_ua_n >= BL_UA_MAX) break;
            size_t tl = strlen(tok);
            if (tl == 0 || tl > BL_VAL_MAX) continue;
            bl_ua_t *r = &g_deny_ua[g_deny_ua_n];
            snprintf(r->pattern, sizeof(r->pattern), "%s", tok);
            snprintf(r->comment, sizeof(r->comment), "yaml");
            r->enabled = 1;
            ++g_deny_ua_n; ++yaml_ua_n;
        }
    }
    /* 3. YAML ua_blacklist 为空 → 追加 NIP 默认 UA 黑名单 */
    if (yaml_ua_n == 0) {
        for (const char *const *pp = g_nip_default_ua_deny; *pp; ++pp) {
            if (g_deny_ua_n >= BL_UA_MAX) break;
            if (!*pp || !**pp) continue;
            size_t tl = strlen(*pp);
            if (tl >= BL_VAL_MAX) continue;
            bl_ua_t *r = &g_deny_ua[g_deny_ua_n];
            snprintf(r->pattern, sizeof(r->pattern), "%s", *pp);
            snprintf(r->comment, sizeof(r->comment), "nip-default");
            r->enabled = 1;
            ++g_deny_ua_n;
        }
    }
    int nc = g_deny_cidr_n, nu = g_deny_ua_n;
    /* ★ REQ-PERF-CIDR-001：seed 完整体替换 deny/allow 表后立即重建索引 */
    bl_rebuild_indexes_locked();
    pthread_rwlock_unlock(&g_bl_rwlock);

    if (yaml_ua_n == 0)
        log_info("security",
                 "fence seed: deny(cidr=%d ua=%d) [nip-default ua loaded]",
                 nc, nu);
    else
        log_info("security",
                 "fence seed: deny(cidr=%d ua=%d) [yaml]", nc, nu);
}
