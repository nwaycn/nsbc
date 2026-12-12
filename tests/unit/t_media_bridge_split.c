/* ============================================================================
 * Unit test: Media Bridge Phase 1 模块化拆分全覆盖测试
 *
 * 覆盖模块：
 *   1. bridge_sdp.c  — bridge_decide 模式决策、bridge_rewrite_sdp 明文/WebRTC 重写、
 *                      mb__is_webrtc_sdp、mb__sdp_fmtp_for_pt、mb__find_dtmf_pt、
 *                      mb__sdp_extract_audio_codecs / video_codecs、
 *                      mb__sdp_ensure_rtcp_mux、mb__sdp_truncate_mlines、
 *                      mb__sdp_answer_fix_directions、mb__sdp_answer_add_ssrc
 *   2. bridge_diag.c — bridge_mgr_create/destroy、bridge_local_ip、bridge_active_count、
 *                      bridge_foreach_call、bridge_call_view、bridge_lookup_relay、
 *                      bridge_negotiated_codec_name、media_bridge_call_has_video /
 *                      request_keyframe / call_video_fmtp 空指针与未注册边界
 *
 * 构建与运行（Linux）：
 *   make build/tests/unit/t_media_bridge_split && ./build/tests/unit/t_media_bridge_split
 *   make SANITIZE=debug BUILD=build-debug build-debug/tests/unit/t_media_bridge_split \
 *     && ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 ./build-debug/tests/unit/t_media_bridge_split
 * ========================================================================== */

#include "../../src/media/bridge/bridge_internal.h"
#include "app_ctx.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 不链接 main.o，提供最小全局上下文 stub */
nsbc_ctx_t *nsbc_get_ctx(void)
{
    return NULL;
}

static void test_sdp_helpers(void)
{
    const char *plain_sdp =
        "v=0\r\n"
        "o=- 1 1 IN IP4 10.0.0.10\r\n"
        "s=nsbc\r\n"
        "c=IN IP4 10.0.0.10\r\n"
        "t=0 0\r\n"
        "m=audio 12000 RTP/AVP 0 8 101\r\n"
        "a=rtpmap:0 PCMU/8000\r\n"
        "a=rtpmap:8 PCMA/8000\r\n"
        "a=rtpmap:101 telephone-event/8000\r\n"
        "a=fmtp:101 0-16\r\n"
        "a=sendrecv\r\n"
        "m=video 12002 RTP/AVP 96\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 profile-level-id=42e01f;packetization-mode=1\r\n"
        "a=sendonly\r\n";

    const char *webrtc_sdp =
        "v=0\r\n"
        "o=- 2 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111 0 101\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:abcd\r\n"
        "a=ice-pwd:123456789012345678901234\r\n"
        "a=fingerprint:sha-256 AA:BB:CC:DD\r\n"
        "a=setup:actpass\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "a=rtpmap:0 PCMU/8000\r\n"
        "a=rtpmap:101 telephone-event/8000\r\n"
        "a=sendrecv\r\n";

    /* 1. WebRTC 判定 */
    assert(mb__is_webrtc_sdp(plain_sdp, strlen(plain_sdp)) == 0);
    assert(mb__is_webrtc_sdp(webrtc_sdp, strlen(webrtc_sdp)) == 1);
    assert(mb__is_webrtc_sdp(NULL, 0) == 0);

    /* 2. fmtp 提取 & DTMF PT 提取 */
    char fmtp[128];
    assert(mb__sdp_fmtp_for_pt(plain_sdp, strlen(plain_sdp), 96, fmtp, sizeof(fmtp)) == 1);
    assert(strstr(fmtp, "profile-level-id=42e01f") != NULL);
    assert(mb__sdp_fmtp_for_pt(plain_sdp, strlen(plain_sdp), 8, fmtp, sizeof(fmtp)) == 0);
    assert(mb__find_dtmf_pt(plain_sdp, strlen(plain_sdp)) == 101);
    assert(mb__find_dtmf_pt("v=0\r\n", 5) == 0);

    /* 3. 音频/视频编解码提取 */
    uint8_t apts[8];
    codec_id_t acids[8];
    int an = mb__sdp_extract_audio_codecs(plain_sdp, strlen(plain_sdp), apts, acids, 8);
    assert(an >= 2);
    assert(apts[0] == 0 && acids[0] == CODEC_PCMU);
    assert(apts[1] == 8 && acids[1] == CODEC_PCMA);

    uint8_t vpts[8];
    int vn = mb__sdp_extract_video_codecs(plain_sdp, strlen(plain_sdp), vpts, 8);
    assert(vn == 1 && vpts[0] == 96);

    /* 4. SDP 重写（明文改地址/端口） */
    char rw[2048];
    int rwlen = bridge_rewrite_sdp(plain_sdp, strlen(plain_sdp),
                                   rw, sizeof(rw), "203.0.113.5", 30000, 30002,
                                   MB_SDP_PLAIN);
    assert(rwlen > 0);
    assert(strstr(rw, "c=IN IP4 203.0.113.5") != NULL);
    assert(strstr(rw, "m=audio 30000 RTP/AVP") != NULL);
    assert(strstr(rw, "m=video 30002 RTP/AVP") != NULL);

    /* 5. rtcp-mux 补齐（仅 BUNDLE 同端口触发）& m-line 截断 & 方向求补 & SSRC 注入 */
    char work[2048];
    memcpy(work, plain_sdp, strlen(plain_sdp) + 1);
    /* 非同端口明文 SDP 不应触发 rtcp-mux 补齐（返回 0） */
    assert(mb__sdp_ensure_rtcp_mux(work, sizeof(work), strlen(work)) == 0);
    /* BUNDLE 同端口 SDP 应补齐 a=rtcp-mux */
    char bundle_sdp[512];
    snprintf(bundle_sdp, sizeof(bundle_sdp),
             "v=0\r\nm=audio 30000 RTP/AVP 0\r\nm=video 30000 RTP/AVP 96\r\n");
    int blen = mb__sdp_ensure_rtcp_mux(bundle_sdp, sizeof(bundle_sdp), strlen(bundle_sdp));
    assert(blen > 0 && strstr(bundle_sdp, "a=rtcp-mux") != NULL);

    /* m-line 截断：2 段截断为 1 段 */
    size_t orig_len = strlen(work);
    int tlen = mb__sdp_truncate_mlines(work, orig_len, 1);
    assert(tlen > 0 && (size_t)tlen < orig_len);
    assert(strstr(work, "m=audio") != NULL);
    assert(strstr(work, "m=video") == NULL);

    /* bridge_rewrite_sdp NULL 参数防御回归 */
    assert(bridge_rewrite_sdp(NULL, 0, rw, sizeof(rw), "1.2.3.4", 1000, 0, MB_SDP_PLAIN) == NSBC_INVAL);
    assert(bridge_rewrite_sdp(plain_sdp, strlen(plain_sdp), NULL, 0, "1.2.3.4", 1000, 0, MB_SDP_PLAIN) == NSBC_INVAL);

    /* 方向求补：offer 为 sendonly → answer 必须修正为 recvonly */
    const char *offer_so =
        "v=0\r\n"
        "o=- 1 1 IN IP4 10.0.0.1\r\n"
        "s=-\r\n"
        "c=IN IP4 10.0.0.1\r\n"
        "t=0 0\r\n"
        "m=audio 9000 RTP/AVP 0\r\n"
        "a=sendonly\r\n";
    char ans_buf[512];
    snprintf(ans_buf, sizeof(ans_buf),
             "v=0\r\n"
             "o=- 2 2 IN IP4 10.0.0.2\r\n"
             "s=-\r\n"
             "c=IN IP4 10.0.0.2\r\n"
             "t=0 0\r\n"
             "m=audio 9002 RTP/AVP 0\r\n"
             "a=sendrecv\r\n");
    size_t alen = strlen(ans_buf);
    alen = mb__sdp_answer_fix_directions(ans_buf, alen, sizeof(ans_buf),
                                         offer_so, strlen(offer_so));
    assert(strstr(ans_buf, "a=recvonly") != NULL);

    /* SSRC 注入 */
    alen = mb__sdp_answer_add_ssrc(ans_buf, alen, sizeof(ans_buf), 0x12345678u);
    assert(strstr(ans_buf, "a=ssrc:305419896 cname:") != NULL);

    puts("  [PASS] bridge_sdp: WebRTC/fmtp/DTMF/codec/rewrite/rtcp-mux/truncate/dir/ssrc");
}

static int g_iter_count = 0;
static int iter_cb(void *call_key, mb_mode_t mode,
                   uint16_t port_a, uint16_t port_b,
                   uint64_t pkts, uint64_t drops, void *ud)
{
    (void)call_key; (void)mode; (void)port_a; (void)port_b;
    (void)pkts; (void)drops; (void)ud;
    g_iter_count++;
    return 0;
}

static void test_decide_and_diag(void)
{
    mb_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.local_ip = "203.0.113.10";

    bridge_mgr_t *m = NULL;
    assert(bridge_mgr_create(&cfg, &m) == NSBC_OK && m != NULL);
    assert(strcmp(bridge_local_ip(m), "203.0.113.10") == 0);
    assert(bridge_active_count(m) == 0);

    /* 模式决策：单边 WebRTC + 明文 answer 强制 SRTP_RELAY；offer-only 阶段返 RELAY；NULL 返 INVAL */
    const char *webrtc_offer =
        "v=0\r\no=- 1 1 IN IP4 0.0.0.0\r\ns=-\r\nt=0 0\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 0\r\na=fingerprint:sha-256 00:11\r\n";
    const char *plain_answer =
        "v=0\r\no=- 2 2 IN IP4 203.0.113.20\r\ns=-\r\nc=IN IP4 203.0.113.20\r\nt=0 0\r\n"
        "m=audio 14000 RTP/AVP 0\r\n";
    mb_mode_t mode = MB_BYPASS;
    assert(bridge_decide(NULL, webrtc_offer, strlen(webrtc_offer), NULL, 0, &mode) == NSBC_INVAL);
    assert(bridge_decide(m, webrtc_offer, strlen(webrtc_offer), NULL, 0, NULL) == NSBC_INVAL);
    assert(bridge_decide(m, webrtc_offer, strlen(webrtc_offer), NULL, 0, &mode) == NSBC_OK);
    assert(mode == MB_RELAY);
    assert(bridge_decide(m, webrtc_offer, strlen(webrtc_offer),
                         plain_answer, strlen(plain_answer), &mode) == NSBC_OK);
    assert(mode == MB_SRTP_RELAY);

    /* 空表与参数防御 */
    g_iter_count = 0;
    assert(bridge_foreach_call(m, iter_cb, NULL) == 0);
    assert(g_iter_count == 0);

    int fake_call = 0;
    mb_view_t view;
    assert(bridge_call_view(NULL, &fake_call, &view) == NSBC_INVAL);
    assert(bridge_call_view(m, &fake_call, &view) == NSBC_NOENT);

    rtp_relay_t *rl = NULL;
    nsbc_sa_t peer[2];
    assert(bridge_lookup_relay(m, &fake_call, &rl, NULL) == NSBC_INVAL);
    assert(bridge_lookup_relay(m, &fake_call, &rl, peer) == NSBC_NOENT);
    char cname[32];
    assert(bridge_negotiated_codec_name(m, &fake_call, 0, cname, sizeof(cname)) == 0);
    assert(bridge_answer_needs_transcode(m, &fake_call) == -1);
    assert(media_bridge_call_has_video(m, &fake_call, 0) == 0);
    assert(media_bridge_request_keyframe(m, &fake_call, 0) == NSBC_NOENT);
    assert(media_bridge_call_video_fmtp(m, &fake_call, 0, cname, sizeof(cname)) == 0);

    /* NULL relay getter 边界 */
    assert(rtp_relay_fd(NULL, 0) == -1);
    assert(rtp_relay_port(NULL, 0) == 0);
    assert(rtp_relay_video_port(NULL, 0) == 0);
    assert(rtp_relay_latched(NULL, 0) == 0);

    bridge_mgr_destroy(m);
    puts("  [PASS] bridge_diag & bridge_decide: 生命周期/模式决策/OAM 只读查询边界");
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    puts("=== t_media_bridge_split: Media Bridge 拆分模块单元与回归测试 ===");
    test_sdp_helpers();
    test_decide_and_diag();
    puts("=== ALL t_media_bridge_split TESTS PASSED ===");
    return 0;
}
