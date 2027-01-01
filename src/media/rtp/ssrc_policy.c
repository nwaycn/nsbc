#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "ssrc_policy.h"

#include <pthread.h>
#include <string.h>

/* ★ RACE-FIX helper：所有公开函数入口持锁，内部 helper (find/alloc_entry/is_aux_pt)
 * 假设调用者已持锁（relay_cb 单线程内串行调用，admit 从 SIP 线程调持锁保护并发）。 */
#define SSRC_LOCK(p)   pthread_mutex_lock(&(p)->mu)
#define SSRC_UNLOCK(p) pthread_mutex_unlock(&(p)->mu)

void ssrc_policy_init(ssrc_policy_t *p, const ssrc_policy_cfg_t *cfg)
{
    memset(p, 0, sizeof(*p));
    pthread_mutex_init(&p->mu, NULL);
    if (cfg)
        p->cfg = *cfg;
    if (p->cfg.switch_idle_ms == 0)
        p->cfg.switch_idle_ms = 5000;
    if (p->cfg.max_sources <= 0 ||
        p->cfg.max_sources > SSRC_POLICY_MAX_SRC)
        p->cfg.max_sources = SSRC_POLICY_MAX_SRC;
}

static int is_aux_pt(const ssrc_policy_t *p, uint8_t pt)
{
    for (int i = 0; i < p->cfg.n_aux_pt; ++i)
        if (p->cfg.aux_pt[i] == pt)
            return 1;
    return 0;
}

static int is_video_pt(const ssrc_policy_t *p, uint8_t pt)
{
    for (int i = 0; i < p->cfg.n_video_pt; ++i)
        if (p->cfg.video_pt[i] == pt)
            return 1;
    return 0;
}

static int is_audio_pt(const ssrc_policy_t *p, uint8_t pt)
{
    for (int i = 0; i < p->cfg.n_audio_pt; ++i)
        if (p->cfg.audio_pt[i] == pt)
            return 1;
    return 0;
}

static src_entry_t *find(ssrc_policy_t *p, uint32_t ssrc)
{
    for (int i = 0; i < p->n; ++i)
        if (p->src[i].used && p->src[i].ssrc == ssrc)
            return &p->src[i];
    return NULL;
}

static src_entry_t *alloc_entry(ssrc_policy_t *p, uint32_t ssrc,
                                uint64_t now)
{
    if (p->n >= p->cfg.max_sources) {
        /* 回收最久未用的非主源、非 SDP 显式预登记项（绝不驱逐 admit 进来的 last_ms=0 预登记槽位） */
        src_entry_t *victim = NULL;
        for (int i = 0; i < p->n; ++i) {
            if (p->src[i].used && !p->src[i].primary && !p->src[i].admitted &&
                (!victim || __atomic_load_n(&p->src[i].last_ms, __ATOMIC_RELAXED) <
                           __atomic_load_n(&victim->last_ms, __ATOMIC_RELAXED)))
                victim = &p->src[i];
        }
        if (!victim)
            return NULL;
        /* R#9 发布顺序保持不变：先 RELEASE 撤下 primary=0，再写其余字段与 ssrc，
         * 由调用方最后 RELEASE 发布 primary=1；绝不与无锁快路径混用非原子写 */
        __atomic_store_n(&victim->primary, 0, __ATOMIC_RELEASE);
        victim->aux = 0;
        victim->admitted = 0;
        victim->used = 0;
        victim->cname_set = 0;
        victim->cname[0] = '\0';
        __atomic_store_n(&victim->pkts, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&victim->ssrc, ssrc, __ATOMIC_RELAXED);
        __atomic_store_n(&victim->last_ms, now, __ATOMIC_RELAXED);
        victim->used = 1;
        return victim;
    }
    src_entry_t *e = &p->src[p->n++];
    e->aux = 0;
    e->admitted = 0;
    __atomic_store_n(&e->primary, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&e->ssrc, ssrc, __ATOMIC_RELAXED);
    __atomic_store_n(&e->last_ms, now, __ATOMIC_RELAXED);
    e->used = 1;
    return e;
}

/* P1-6 快路径专用：原子读 n_aux_pt（ACQUIRE）后只读已发布下标的 aux_pt（先写后发布，不再改）。
 * 若命中 aux_pt 则返回 1，由调用方回落加锁路径处理 aux/aux_pt 匹配判定。 */
static int fast_aux_pt(const ssrc_policy_t *p, uint8_t pt)
{
    int n = __atomic_load_n(&p->cfg.n_aux_pt, __ATOMIC_ACQUIRE);
    for (int i = 0; i < n; ++i)
        if (p->cfg.aux_pt[i] == pt)
            return 1;
    return 0;
}

void ssrc_policy_admit(ssrc_policy_t *p, uint32_t ssrc, int aux)
{
    SSRC_LOCK(p);  /* P1: 并发保护 — SIP 线程 call ↔ reactor on_rtp */
    src_entry_t *e = find(p, ssrc);
    if (!e)
        e = alloc_entry(p, ssrc, 0);
    if (e) {
        e->aux = aux;
        e->admitted = 1;   /* 显式预登记标记：在 RELEASE primary=1 之前写好 */
        /* REQ-MEDIA-SSRC-003：预登记的非 aux SSRC = 合法主源，直接标 primary。
         * 之前只设 aux 不设 primary → ssrc_policy_on_rtp 判定时
         * "found entry + !primary + !aux" 还是 SRC_DEC_DROP，admit 白加。
         * WebRTC unified-plan 每个 m-line 各一个 primary（audio + video），
         * 多 primary 同时存在是合法的。 */
        if (!aux) {
            __atomic_store_n(&e->primary, 1, __ATOMIC_RELEASE);
            /* 同时置 learned_primary=1，挡住未登记的新 SSRC 被"先到先学"放行。
             * 攻击者随机 SSRC 会命中 inject_drops++ 路径而非新 primary。 */
            p->learned_primary = 1;
        }
    }
    SSRC_UNLOCK(p);
}

/* P2-17 RACE-FIX：以下 4 个配置写入函数由 SIP 线程调用，而 reactor 线程
 * 在 ssrc_policy_on_rtp / is_aux_pt / is_video_pt 中并发读取同一 cfg/src。
 * 原实现无锁 → PT 表与 primary 标记半更新。统一改用实例锁。 */
void ssrc_policy_set_aux_pt(ssrc_policy_t *p, uint8_t pt)
{
    SSRC_LOCK(p);
    if (p->cfg.n_aux_pt < 8) {
        int idx = p->cfg.n_aux_pt;
        p->cfg.aux_pt[idx] = pt;
        __atomic_store_n(&p->cfg.n_aux_pt, idx + 1, __ATOMIC_RELEASE);
    }
    SSRC_UNLOCK(p);
}

void ssrc_policy_set_video_pt(ssrc_policy_t *p, uint8_t pt)
{
    SSRC_LOCK(p);
    if (p->cfg.n_video_pt < 8) {
        /* 去重 */
        int dup = 0;
        for (int i = 0; i < p->cfg.n_video_pt; ++i)
            if (p->cfg.video_pt[i] == pt) { dup = 1; break; }
        if (!dup)
            p->cfg.video_pt[p->cfg.n_video_pt++] = pt;
    }
    SSRC_UNLOCK(p);
}

void ssrc_policy_set_audio_pt(ssrc_policy_t *p, uint8_t pt)
{
    SSRC_LOCK(p);
    if (p->cfg.n_audio_pt < 8) {
        int dup = 0;
        for (int i = 0; i < p->cfg.n_audio_pt; ++i)
            if (p->cfg.audio_pt[i] == pt) { dup = 1; break; }
        if (!dup)
            p->cfg.audio_pt[p->cfg.n_audio_pt++] = pt;
    }
    SSRC_UNLOCK(p);
}

void ssrc_policy_retarget(ssrc_policy_t *p)
{
    /* 主源标记清除但保留 CNAME：CNAME 相同的源直接恢复；其余重新学习 */
    SSRC_LOCK(p);
    p->learned_primary = 0;
    for (int i = 0; i < p->n; ++i) {
        if (p->src[i].used) {
            if (p->src[i].primary)
                __atomic_store_n(&p->src[i].primary, 0, __ATOMIC_RELEASE);
            p->src[i].admitted = 0;
        }
    }
    SSRC_UNLOCK(p);
}

void ssrc_policy_set_local(ssrc_policy_t *p, uint32_t local_ssrc)
{
    SSRC_LOCK(p);
    __atomic_store_n(&p->cfg.local_ssrc, local_ssrc, __ATOMIC_RELEASE);
    SSRC_UNLOCK(p);
}

src_decision_t ssrc_policy_on_rtp(ssrc_policy_t *p, uint32_t ssrc,
                                  uint8_t pt, uint64_t now_ms)
{
    /* P1-6 无锁稳态快路径：只放行「已明确锁定为 primary 的既有 SSRC 普通媒体包」。
     * 判定条件与内存序论证：
     *  1) ssrc 非 0 且不等于 local_ssrc（local_ssrc 用 ACQUIRE 读，写方在 set_local 内 RELEASE 发布），
     *     且 pt 不在 aux_pt 内；碰撞、aux_pt 命中均回落加锁路径做完整 PT 匹配与计数。
     *  2) 槽位上先 ACQUIRE 读 primary==1，再 ACQUIRE 读同槽 ssrc 比对相等：
     *     写方先原子写好 ssrc（在 alloc_entry 内），最后才 RELEASE store 发布 primary=1；
     *     而槽位回收复用又先 RELEASE store 把 primary 清 0 再改 ssrc（且只对 !primary 槽位回收），
     *     retarget / 发言切换同样原子清 primary。
     *     故 acquire(primary==1) 与 acquire(ssrc) 的 happens-before 链保证：读到 primary==1 后再读到
     *     的 ssrc 必属于该 primary 代，且该代存活期间 ssrc 不变。若并发发生 retarget/切换/复用，
     *     本次判定按线性化点等价于状态变更前的合法并发结果（不会把非 primary 或别的 SSRC 错放）。
     *  3) last_ms / pkts 用 RELAXED 原子更新，加锁侧读 last_ms 也全部用 RELAXED 原子读，
     *     保证发言切换空闲阈值与最久未用槽位回收仍看到活跃主源时间戳。
     *  其余任何状态迁移、新 SSRC、aux、丢弃判定一律走原 SSRC_LOCK 完整逻辑，行为不变。 */
    if (ssrc != 0 &&
        ssrc != __atomic_load_n(&p->cfg.local_ssrc, __ATOMIC_ACQUIRE) &&
        !fast_aux_pt(p, pt)) {
        for (int i = 0; i < SSRC_POLICY_MAX_SRC; ++i) {
            src_entry_t *slot = &p->src[i];
            if (__atomic_load_n(&slot->primary, __ATOMIC_ACQUIRE) != 1)
                continue;
            if (__atomic_load_n(&slot->ssrc, __ATOMIC_ACQUIRE) != ssrc)
                continue;
            __atomic_store_n(&slot->last_ms, now_ms, __ATOMIC_RELAXED);
            __atomic_fetch_add(&slot->pkts, 1, __ATOMIC_RELAXED);
            return SRC_DEC_PRIMARY;
        }
    }

    SSRC_LOCK(p);  /* P1: 并发保护 — SIP 线程 admit ↔ reactor RTP 回调 */

    /* RFC3550 §8.2 collision */
    if (ssrc == p->cfg.local_ssrc && ssrc != 0) {
        __atomic_add_fetch(&p->collision_drops, 1, __ATOMIC_RELAXED);
        SSRC_UNLOCK(p);
        return SRC_DEC_DROP;
    }

    src_entry_t *e = find(p, ssrc);
    int aux_pt = is_aux_pt(p, pt);

    if (e) {
        __atomic_fetch_add(&e->pkts, 1, __ATOMIC_RELAXED);
        if (e->primary) {
            __atomic_store_n(&e->last_ms, now_ms, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_PRIMARY;
        }
        /* SRC_DEC_AUX 必须要求当前包 PT 命中 aux_pt：不再做 e->aux=1 永久粘性提升，
         * 防止攻击者用一个 RTX PT 包为任意 SSRC 换来后续任意 PT 全放行。 */
        if (e->aux && aux_pt) {
            __atomic_store_n(&e->last_ms, now_ms, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_AUX;
        }
        /* 被切换降级/CNAME 预登记的非 aux 条目：收到 SDP 音视频白名单 PT 允许恢复为 primary，
         * 修复降级后 find 命中即永久 DROP 的黑洞；同时不刷新被拒包的 last_ms。 */
        if (!e->aux && (is_audio_pt(p, pt) || is_video_pt(p, pt))) {
            __atomic_store_n(&e->primary, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&e->last_ms, now_ms, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_PRIMARY;
        }
        SSRC_UNLOCK(p);
        return SRC_DEC_DROP;
    }

    /* 全新 SSRC 携带 aux_pt：已锁定 SDP 白名单时不为陌生 SSRC 自动建 aux 项（只认 admit 登记的）；
     * 未预登记 SSRC 的传统 SIP 场景允许受限学习，但满表时不驱逐既有合法槽位。 */
    if (aux_pt) {
        if (p->learned_primary || p->n >= p->cfg.max_sources) {
            __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_DROP;
        }
        e = alloc_entry(p, ssrc, now_ms);
        if (e) {
            e->aux = 1;
            SSRC_UNLOCK(p);
            return SRC_DEC_AUX;
        }
        __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
        SSRC_UNLOCK(p);
        return SRC_DEC_DROP;
    }

    if (!p->learned_primary) {
        e = alloc_entry(p, ssrc, now_ms);
        if (!e) {
            __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_DROP;
        }
        __atomic_store_n(&e->primary, 1, __ATOMIC_RELEASE);
        p->learned_primary = 1;
        SSRC_UNLOCK(p);
        return SRC_DEC_PRIMARY;
    }

    /* ★ REQ-MEDIA-VIDEO-003 / REQ-MEDIA-AUDIO-003：audio/video PT 白名单放行
     * 传统 SIP 终端 SDP 不带 a=ssrc:，SSRC 未预登记。但
     * media_bridge.c:admit_ssrc_from_sdp 已从 m=audio / m=video 行 fmt-list
     * 提取 PT 进 audio_pt[] / video_pt[] 白名单。全新 SSRC 只要 PT 命中
     * 白名单 → 放行作为独立 primary（audio track 与 video track 是并列主源）。
     *
     * 关键场景：G.729 带 DTX 时音频首包可能晚于视频首包。若只认 video
     * 白名单，视频 SSRC 先占住"第一个源"，音频 SSRC 会被判第三个源永久
     * 丢弃 → 对端完全听不到本端语音（原来只测 PCMA 时不复现）。
     *
     * 安全边界：
     *   - 两张 PT 表都由 SDP 解析填充，不是运行时动态信任
     *   - collision 检测在最前面，撞我们自己的 SSRC 仍被 drop
     *   - max_sources 上限 8，源太多会走回收逻辑
     *   - 非 audio/video/aux PT → 走下面的发言切换或 drop（保持安全语义） */
    if (is_audio_pt(p, pt) || is_video_pt(p, pt)) {
        e = alloc_entry(p, ssrc, now_ms);
        if (e) {
            __atomic_store_n(&e->primary, 1, __ATOMIC_RELEASE);
            SSRC_UNLOCK(p);
            return SRC_DEC_PRIMARY;
        }
        __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
        SSRC_UNLOCK(p);
        return SRC_DEC_DROP;
    }

    /* 发言切换：仅限 RTP 媒体 PT（pt < 128，排除 bridge 传入的 RTCP 类型号 200/201 等触发切换），
     * 只对非 SDP admit 的自动学习主源做静默挤占，避免误降级 BUNDLE 下多个合法静态主源；
     * cur 取最久未活跃且 last_ms>0 者（不拿 last_ms==0 的未发包预登记源开刀）。 */
    if (pt < 128) {
        src_entry_t *cur = NULL;
        uint64_t cur_last = 0;
        for (int i = 0; i < p->n; ++i) {
            if (!p->src[i].used || !p->src[i].primary || p->src[i].admitted)
                continue;
            uint64_t lms = __atomic_load_n(&p->src[i].last_ms, __ATOMIC_RELAXED);
            if (lms == 0 || now_ms < lms)
                continue;
            if (!cur || lms < cur_last) {
                cur = &p->src[i];
                cur_last = lms;
            }
        }
        if (cur && now_ms - cur_last >= p->cfg.switch_idle_ms) {
            __atomic_store_n(&cur->primary, 0, __ATOMIC_RELEASE);
            e = alloc_entry(p, ssrc, now_ms);
            if (!e) {
                __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
                SSRC_UNLOCK(p);
                return SRC_DEC_DROP;
            }
            __atomic_store_n(&e->primary, 1, __ATOMIC_RELEASE);
            __atomic_add_fetch(&p->switches, 1, __ATOMIC_RELAXED);
            SSRC_UNLOCK(p);
            return SRC_DEC_NEW_PRIMARY;
        }
    }

    __atomic_add_fetch(&p->inject_drops, 1, __ATOMIC_RELAXED);
    SSRC_UNLOCK(p);
    return SRC_DEC_DROP;
}

int ssrc_policy_on_cname(ssrc_policy_t *p, uint32_t ssrc, const char *cname,
                         size_t clen, uint64_t now_ms)
{
    SSRC_LOCK(p);  /* P1: 并发保护 */
    if (clen >= SSRC_CNAME_MAX)
        clen = SSRC_CNAME_MAX - 1;
    src_entry_t *e = find(p, ssrc);
    if (!e) {
        /* RTCP 先到：预登记，等 RTP 学习时核对 */
        e = alloc_entry(p, ssrc, now_ms);
        if (!e) {
            SSRC_UNLOCK(p);
            return 0;
        }
    }
    if (e->cname_set && (strlen(e->cname) != clen ||
                         memcmp(e->cname, cname, clen))) {
        __atomic_add_fetch(&p->cname_drops, 1, __ATOMIC_RELAXED);
        SSRC_UNLOCK(p);
        return 0;
    }
    if (!e->cname_set) {
        memcpy(e->cname, cname, clen);
        e->cname[clen] = '\0';
        e->cname_set = 1;
    }
    SSRC_UNLOCK(p);
    return 1;
}

uint64_t ssrc_policy_inject_drops(const ssrc_policy_t *p)
{
    /* 媒体线程 ++ 递增（plain，单线程 per pol 实例）；OAM 低频读经此
     * getter 统一用 __atomic_load_n，防御 TSan/弱内存模型（ARM）。 */
    return __atomic_load_n(&p->inject_drops, __ATOMIC_ACQUIRE);
}
uint64_t ssrc_policy_collision_drops(const ssrc_policy_t *p)
{
    return __atomic_load_n(&p->collision_drops, __ATOMIC_ACQUIRE);
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
