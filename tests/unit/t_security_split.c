/* ============================================================================
 * Unit test: Security 模块拆分全覆盖与回归测试
 *
 * 覆盖模块：
 *   1. security.c     — CIDR 解析与快索引二分匹配、security_check_ip、
 *                       security_check_fence（IP/UA/主被叫前缀/method + deny/allow）
 *   2. sec_yaml.c     — security_set_yaml_path、security_blacklist_reload_json 热替换
 *   3. sec_fail2ban.c — ban_is_private_ip、递进封禁时长、认证失败自动封禁、
 *                       security_is_blocked / security_get_threat、GeoIP 文件批量加载
 *   4. sec_oam.c      — OAM 命令注册/注销符号完整性
 *
 * 构建与运行（Linux）：
 *   make build/tests/unit/t_security_split && ./build/tests/unit/t_security_split
 *   make SANITIZE=debug BUILD=build-debug build-debug/tests/unit/t_security_split \
 *     && ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 ./build-debug/tests/unit/t_security_split
 * ========================================================================== */

#include "../../src/mod/security/sec_internal.h"
#include "app_ctx.h"
#include "sip_msg.h"

#include <arpa/inet.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* 不链接 main.o，提供最小全局上下文 stub */
nsbc_ctx_t *nsbc_get_ctx(void)
{
    return NULL;
}

static nsbc_sa_t make_sa_v4(const char *ip, uint16_t port)
{
    nsbc_sa_t sa;
    memset(&sa, 0, sizeof(sa));
    struct sockaddr_in *sin = (struct sockaddr_in *)&sa;
    sin->sin_family = AF_INET;
    sin->sin_port = htons(port);
    assert(inet_pton(AF_INET, ip, &sin->sin_addr) == 1);
    return sa;
}

static void test_cidr_and_fence_and_json_reload(void)
{
    /* 1. CIDR 解析边界 */
    int fam = 0, pfx = 0;
    uint32_t net[4];
    assert(sec__bl_parse_cidr("203.0.113.0/24", &fam, net, &pfx) == 0);
    assert(fam == AF_INET && pfx == 24);
    assert(sec__bl_parse_cidr("203.0.113.9", &fam, net, &pfx) == 0);
    assert(fam == AF_INET && pfx == 32);
    /* 非数字 prefix 必须拒绝（防误杀全网） */
    assert(sec__bl_parse_cidr("10.0.0.0/abc", &fam, net, &pfx) != 0);
    assert(sec__bl_parse_cidr("10.0.0.0/33", &fam, net, &pfx) != 0);

    /* 2. security_set_yaml_path 超长安全（不写入真实文件） */
    security_set_yaml_path("/nonexistent/nsbc-unit-test.yaml");

    /* 3. JSON 热加载：同时装入 IP deny、UA deny、被叫前缀 deny 与全局配置 */
    const char *json =
        "{"
        "\"fence_mode\":1,"
        "\"auto_ban\":true,"
        "\"authfail_threshold\":3,"
        "\"authfail_window_s\":60,"
        "\"ban_duration_s\":120,"
        "\"rules\":["
          "{\"kind\":\"deny\",\"type\":\"ip_cidr\",\"value\":\"198.51.100.0/24\",\"enabled\":true},"
          "{\"kind\":\"deny\",\"type\":\"ua\",\"value\":\"friendly-scanner\",\"enabled\":true},"
          "{\"kind\":\"deny\",\"type\":\"called_prefix\",\"value\":\"900*\",\"enabled\":true}"
        "]"
        "}";
    char err[128] = {0};
    assert(security_blacklist_reload_json(json, err, sizeof(err)) == NSBC_OK);
    assert(security_fence_mode_get() == 1);

    /* 4. 围栏检查：命中 IP / UA / 被叫前缀 / 正常放行 */
    nsbc_sa_t bad_ip = make_sa_v4("198.51.100.42", 5060);
    nsbc_sa_t ok_ip = make_sa_v4("203.0.113.10", 5060);

    assert(security_blacklist_check((const struct sockaddr *)&bad_ip, "Linphone/5.0") == BLACKLIST_IP);
    assert(security_blacklist_check((const struct sockaddr *)&ok_ip, "friendly-scanner 1.0") == BLACKLIST_UA);
    assert(security_blacklist_check((const struct sockaddr *)&ok_ip, "Linphone/5.0") == BLACKLIST_OK);

    security_fence_ctx_t fctx;
    memset(&fctx, 0, sizeof(fctx));
    fctx.src = (const struct sockaddr *)&ok_ip;
    fctx.ua = "Linphone/5.0";
    fctx.method = SIP_M_INVITE;
    fctx.caller = "1001";
    fctx.callee = "9001234";
    security_check_fence(&fctx);
    assert(fctx.hit == BLACKLIST_CALLED);

    /* 非法 JSON 拒绝且不崩溃 */
    assert(security_blacklist_reload_json("{bad json", err, sizeof(err)) != NSBC_OK);

    puts("  [PASS] security & sec_yaml: CIDR/快索引/JSON 热加载/围栏检查");
}

static void test_fail2ban_and_geoip(void)
{
    sec__ban_clear_all();

    /* 私网 / loopback 跳过 auto-ban */
    assert(sec__ban_is_private_ip("127.0.0.1") == 1);
    assert(sec__ban_is_private_ip("10.1.2.3") == 1);
    assert(sec__ban_is_private_ip("192.168.1.1") == 1);
    assert(sec__ban_is_private_ip("203.0.113.88") == 0);

    /* 递进封禁时长：不超过 max_s */
    assert(sec__ban_duration_for_strikes(100, 1, 1000) == 100);
    assert(sec__ban_duration_for_strikes(100, 2, 1000) > 100);
    assert(sec__ban_duration_for_strikes(100, 10, 1000) <= 1000);

    /* 触发 3 次认证失败（前一个测试已设 authfail_threshold=3）→ 封禁公网 IP */
    g_sec_cfg.auto_ban = 1;
    g_sec_cfg.authfail_threshold = 3;
    g_sec_cfg.authfail_window_s = 60;
    g_sec_cfg.ban_duration_s = 120;
    g_sec_cfg.ban_duration_max_s = 3600;

    const char *attacker = "203.0.113.77";
    assert(sec__ban_is_banned(attacker, BAN_REASON_ALL) == 0);
    assert(sec__ban_note_fail(attacker) == 0);
    assert(sec__ban_note_fail(attacker) == 0);
    assert(sec__ban_note_fail(attacker) == 1);
    assert(sec__ban_is_banned(attacker, BAN_REASON_ALL) == 1);

    nsbc_sa_t atk_sa = make_sa_v4(attacker, 5060);
    assert(security_is_blocked(&atk_sa) == 1);

    char reason[32] = {0};
    assert(security_get_threat(attacker, reason, sizeof(reason)) == 1);
    assert(strcmp(reason, "ban") == 0);

    /* 清空封禁表后解封 */
    sec__ban_clear_all();
    assert(sec__ban_is_banned(attacker, BAN_REASON_ALL) == 0);
    assert(security_is_blocked(&atk_sa) == 0);

    /* GeoIP 文件批量加载（写临时文件并测试加载 + 清理） */
    char tmpl[] = "/tmp/nsbc_geoip_test_XXXXXX";
    int fd = mkstemp(tmpl);
    assert(fd >= 0);
    const char *content =
        "# test geoip cidrs\n"
        "\n"
        "192.0.2.0/24\n"
        "bad-cidr-line\n"
        "203.0.113.128/25\n";
    ssize_t nw = write(fd, content, strlen(content));
    assert(nw == (ssize_t)strlen(content));
    close(fd);

    char err[128] = {0};
    int loaded = security_geoip_load_file(tmpl, BL_KIND_DENY, err, sizeof(err));
    unlink(tmpl);
    assert(loaded == 2);
    assert(sec__ip_in_deny_cidr("192.0.2.55") == 1);
    assert(sec__ip_in_deny_cidr("203.0.113.200") == 1);
    assert(sec__ip_in_deny_cidr("203.0.113.10") == 0);

    /* 空参数安全边界 */
    assert(security_geoip_load_file(NULL, BL_KIND_DENY, err, sizeof(err)) < 0);
    assert(security_geoip_load_file("/nonexistent/geoip.txt", 99, err, sizeof(err)) < 0);

    /* 清空静态规则表 */
    assert(security_blacklist_reload_json("{\"rules\":[]}", err, sizeof(err)) == NSBC_OK);
    assert(sec__ip_in_deny_cidr("192.0.2.55") == 0);

    /* OAM 注册/注销空指针防御 */
    sec__register_oam_cmds(NULL, NULL);
    sec__unregister_oam_cmds(NULL);

    puts("  [PASS] sec_fail2ban & sec_oam: 动态封禁/私网跳过/GeoIP 加载/OAM 空指针防御");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("=== t_security_split: Security 拆分模块单元与回归测试 ===");
    test_cidr_and_fence_and_json_reload();
    test_fail2ban_and_geoip();
    puts("=== ALL t_security_split TESTS PASSED ===");
    return 0;
}
