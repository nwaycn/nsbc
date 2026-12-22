/* 会议室控制面（REQ-MEET-001~004）
 *
 * 职责边界：
 *   - 房间配置（PIN/上限/混音模式/视频模式/锁定/录音）与成员表；
 *   - 角色判定（mod_pin → 主持人，pin → 普通成员，公开房首位自动主持人）；
 *   - 主持人 DTMF 指令语义（*1 静音 / *2 举手 / *3 锁房 / *4 录音）；
 *   - OAM/REST 共用的 `conference <url> <verb>` 命令渲染。
 *
 * 不做任何媒体动作：混音/编码/转发在 conf_engine.c；本文件的"踢人/转接"
 * 只把 call_key 交给引擎与 b2bua。
 *
 * 线程安全：单把全局互斥锁保护房间/成员表。命令执行不能在持锁期间调
 * b2b_terminate（同步销毁会回调 conf_engine_detach → 再次取锁），因此
 * 所有"动作型"命令先做快照，释放锁后再执行。
 */
#include "conference.h"
#include "conf_engine.h"
#include "b2bua.h"
#include "callctrl.h"
#include "log.h"
#include "event_bus.h"

#include <pthread.h>
#include <stdarg.h>
#include <strings.h>
#include <time.h>

#define CONF_TENANT_MAX 32

typedef struct {
    conf_room_t   cfg;
    conf_member_t members[CONF_MEMBER_MAX];
    int           n_members;
    uint64_t      created_ms;
    int           n_dialing;   /* 外呼入会进行中计数（并发上限保护） */
    int           used;
} conf_room_slot_t;

struct conf_mgr {
    pthread_mutex_t  lock;
    conf_room_slot_t rooms[CONF_ROOM_CAP];
    int              n_rooms;
};

static conf_mgr_t  g_conf_mgr;
static pthread_once_t g_conf_once = PTHREAD_ONCE_INIT;

/* 房间类型（用户语义层）的渲染名；实现在 cmd_get 之前 */
static const char *conf_room_type_name(const conf_room_t *cfg);

/* 外呼入会回调（组合根注入；控制面不直接依赖 b2b_core 装配） */
static conf_dial_fn g_conf_dial_fn;
static void        *g_conf_dial_ud;

void conf_set_dial_fn(conf_dial_fn fn, void *ud)
{
    g_conf_dial_fn = fn;
    g_conf_dial_ud = ud;
}

/* 提示音播放（控制面读文件，媒体线程叠加；见文件底部实现） */
static void conf_play_wav(const char *tenant, const char *room,
                          const char *path);

static void conf_mgr_init_once(void)
{
    memset(&g_conf_mgr, 0, sizeof(g_conf_mgr));
    pthread_mutex_init(&g_conf_mgr.lock, NULL);
}

conf_mgr_t *conf_global(void)
{
    pthread_once(&g_conf_once, conf_mgr_init_once);
    return &g_conf_mgr;
}

/* ------------------------------------------------------------------ */
/* 房间查找                                                            */
/* ------------------------------------------------------------------ */
static conf_room_slot_t *room_find_locked(conf_mgr_t *m, const char *tenant,
                                          const char *name)
{
    if (!m || !name || !name[0])
        return NULL;
    for (int i = 0; i < m->n_rooms; ++i) {
        conf_room_slot_t *s = &m->rooms[i];
        if (!s->used || strcmp(s->cfg.name, name) != 0)
            continue;
        if (!tenant || !tenant[0] || !s->cfg.tenant[0] ||
            strcasecmp(s->cfg.tenant, tenant) == 0)
            return s;
    }
    /* 租户不匹配时按名字兜底：拨号规则里的 conference:<room> 不带租户 */
    if (tenant && tenant[0]) {
        for (int i = 0; i < m->n_rooms; ++i) {
            conf_room_slot_t *s = &m->rooms[i];
            if (s->used && strcmp(s->cfg.name, name) == 0)
                return s;
        }
    }
    return NULL;
}

static conf_member_t *member_find_locked(conf_mgr_t *m, const void *call_key,
                                         conf_room_slot_t **out_room)
{
    if (!m || !call_key)
        return NULL;
    for (int i = 0; i < m->n_rooms; ++i) {
        conf_room_slot_t *s = &m->rooms[i];
        if (!s->used)
            continue;
        for (int j = 0; j < CONF_MEMBER_MAX; ++j) {
            if (s->members[j].used && s->members[j].call_key == call_key) {
                if (out_room)
                    *out_room = s;
                return &s->members[j];
            }
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* URL 解析：[conference:]<room>[@<profile>][:<pin>]                    */
/* ------------------------------------------------------------------ */
int conf_url_parse(const char *url, char *room, size_t room_sz,
                   char *profile, size_t profile_sz,
                   char *pin, size_t pin_sz)
{
    const char *p;
    const char *at;
    const char *colon;
    size_t rlen;

    if (!url || !room || room_sz == 0)
        return NSBC_INVAL;
    room[0] = '\0';
    if (profile && profile_sz)
        profile[0] = '\0';
    if (pin && pin_sz)
        pin[0] = '\0';

    p = url;
    if (!strncmp(p, "conference:", 11))
        p += 11;
    while (*p == ' ' || *p == '\t')
        ++p;
    if (!*p)
        return NSBC_INVAL;

    at = strchr(p, '@');
    colon = strchr(p, ':');
    if (colon && at && colon > at)
        colon = strchr(at + 1, ':');

    rlen = at ? (size_t)(at - p) : (colon ? (size_t)(colon - p) : strlen(p));
    if (rlen == 0 || rlen >= room_sz || rlen >= CONF_NAME_MAX)
        return NSBC_INVAL;
    memcpy(room, p, rlen);
    room[rlen] = '\0';

    if (at) {
        const char *ps = at + 1;
        const char *pe = colon ? colon : ps + strlen(ps);
        size_t plen = (size_t)(pe - ps);
        if (profile && profile_sz && plen > 0) {
            if (plen >= profile_sz)
                plen = profile_sz - 1;
            memcpy(profile, ps, plen);
            profile[plen] = '\0';
        }
    }
    if (colon && pin && pin_sz) {
        size_t plen = strlen(colon + 1);
        if (plen >= pin_sz)
            plen = pin_sz - 1;
        memcpy(pin, colon + 1, plen);
        pin[plen] = '\0';
    }
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* 房间配置                                                            */
/* ------------------------------------------------------------------ */
static void room_cfg_defaults(conf_room_t *r)
{
    memset(r, 0, sizeof(*r));
    snprintf(r->tenant, sizeof(r->tenant), "default");
    snprintf(r->profile, sizeof(r->profile), "default");
    snprintf(r->video_mode, sizeof(r->video_mode), "sfu");
    snprintf(r->layout, sizeof(r->layout), "grid-2x2");
    snprintf(r->video_codec, sizeof(r->video_codec), "h264");
    snprintf(r->record_mode, sizeof(r->record_mode), "mix");
    r->max_members = CONF_ROOM_MEMBER_MAX;
    r->mix_mode = 1; /* 默认单讲者（谁大声全场听谁）；2=全员混音 */
    r->video = 0;
    r->enabled = 1;
}

int conf_room_upsert(conf_mgr_t *m, const conf_room_t *r)
{
    conf_room_slot_t *s;
    if (!m || !r || !r->name[0])
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, r->tenant, r->name);
    if (s) {
        s->cfg = *r;
        if (s->cfg.max_members <= 0 ||
            s->cfg.max_members > CONF_ROOM_MEMBER_MAX)
            s->cfg.max_members = CONF_ROOM_MEMBER_MAX;
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }
    if (m->n_rooms >= CONF_ROOM_CAP) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOSPC;
    }
    s = &m->rooms[m->n_rooms++];
    memset(s, 0, sizeof(*s));
    s->cfg = *r;
    if (s->cfg.max_members <= 0 ||
        s->cfg.max_members > CONF_ROOM_MEMBER_MAX)
        s->cfg.max_members = CONF_ROOM_MEMBER_MAX;
    s->used = 1;
    s->created_ms = nsbc_now_ms();
    pthread_mutex_unlock(&m->lock);
    return NSBC_OK;
}

int conf_room_remove(conf_mgr_t *m, const char *tenant, const char *name)
{
    if (!m || !name)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < m->n_rooms; ++i) {
        conf_room_slot_t *s = &m->rooms[i];
        if (!s->used || strcmp(s->cfg.name, name) != 0)
            continue;
        if (tenant && tenant[0] && s->cfg.tenant[0] &&
            strcasecmp(s->cfg.tenant, tenant) != 0)
            continue;
        if (s->n_members > 0) {
            pthread_mutex_unlock(&m->lock);
            return NSBC_AGAIN; /* 有人不允许直接删（先 kick 清场） */
        }
        *s = m->rooms[--m->n_rooms];
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }
    pthread_mutex_unlock(&m->lock);
    return NSBC_NOENT;
}

const conf_room_t *conf_room_get(conf_mgr_t *m, const char *tenant,
                                 const char *name)
{
    conf_room_slot_t *s;
    const conf_room_t *out = NULL;
    if (!m)
        return NULL;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, name);
    if (s)
        out = &s->cfg;
    pthread_mutex_unlock(&m->lock);
    return out;
}

const conf_room_t *conf_room_get_by_name(conf_mgr_t *m, const char *name)
{
    return conf_room_get(m, NULL, name);
}

/* ------------------------------------------------------------------ */
/* JSON reload（Web `conference.reload`）                              */
/* ------------------------------------------------------------------ */
#include <cjson/cJSON.h>

static void json_str(const cJSON *o, const char *key, char *out, size_t cap,
                     const char *def)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsString(it) && it->valuestring) {
        snprintf(out, cap, "%s", it->valuestring);
    } else if (def) {
        snprintf(out, cap, "%s", def);
    }
}

static int json_int(const cJSON *o, const char *key, int def)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(o, key);
    if (cJSON_IsNumber(it))
        return it->valueint;
    if (cJSON_IsBool(it))
        return cJSON_IsTrue(it) ? 1 : 0;
    if (cJSON_IsString(it) && it->valuestring)
        return atoi(it->valuestring);
    return def;
}

int conf_rooms_reload_json(const char *json, char *err, size_t errsz)
{
    conf_mgr_t *m = conf_global();
    cJSON *root;
    int i, n = 0;
    char seen[CONF_ROOM_CAP][CONF_NAME_MAX];
    int n_seen = 0;

    if (err && errsz)
        err[0] = '\0';
    if (!json || !json[0]) {
        if (err && errsz)
            snprintf(err, errsz, "empty payload");
        return NSBC_INVAL;
    }
    root = cJSON_Parse(json);
    if (!root) {
        if (err && errsz)
            snprintf(err, errsz, "invalid json");
        return NSBC_PROTO;
    }
    if (!cJSON_IsArray(root)) {
        cJSON_Delete(root);
        if (err && errsz)
            snprintf(err, errsz, "payload must be an array");
        return NSBC_PROTO;
    }

    cJSON *it = NULL;
    cJSON_ArrayForEach(it, root) {
        conf_room_t cfg;
        if (!cJSON_IsObject(it))
            continue;
        room_cfg_defaults(&cfg);
        json_str(it, "name", cfg.name, sizeof(cfg.name), NULL);
        if (!cfg.name[0])
            continue;
        json_str(it, "tenant", cfg.tenant, sizeof(cfg.tenant), "default");
        json_str(it, "profile", cfg.profile, sizeof(cfg.profile), "default");
        json_str(it, "pin", cfg.pin, sizeof(cfg.pin), "");
        json_str(it, "mod_pin", cfg.mod_pin, sizeof(cfg.mod_pin), "");
        json_str(it, "video_mode", cfg.video_mode, sizeof(cfg.video_mode), "sfu");
        json_str(it, "audio_codecs", cfg.audio_codecs,
                 sizeof(cfg.audio_codecs), "PCMA,PCMU");
        cfg.max_members = json_int(it, "max_members", CONF_ROOM_MEMBER_MAX);
        cfg.announce_join_leave = json_int(it, "announce_join_leave", 0);
        cfg.record_enabled = json_int(it, "record_enabled", 0);
        cfg.locked = json_int(it, "locked", 0);
        cfg.wait_for_moderator = json_int(it, "wait_for_moderator", 0);
        cfg.mix_mode = json_int(it, "mix_mode", 1);
        cfg.video = json_int(it, "video", 0);
        /*  视频开关以 video_mode 为准：只有显式 none 才算关闭。
         *  历史库/前端只改 video_mode、或 video 布尔没落库时，video=0 会让
         *  conf_sdp_filter() 把整段 m=video 从会议 answer 里摘掉，终端因此
         *  建不起来视频会话（日志表现为"无视频会话"、会议里全是黑屏）。 */
        if (!cfg.video && cfg.video_mode[0] &&
            strcasecmp(cfg.video_mode, "none") != 0)
            cfg.video = 1;
        cfg.enabled = json_int(it, "enabled", 1);
        json_str(it, "display_name", cfg.display_name,
                 sizeof(cfg.display_name), "");
        json_str(it, "layout", cfg.layout, sizeof(cfg.layout), "grid-2x2");
        json_str(it, "video_codec", cfg.video_codec,
                 sizeof(cfg.video_codec), "h264");
        json_str(it, "welcome_sound", cfg.welcome_sound,
                 sizeof(cfg.welcome_sound), "");
        json_str(it, "moh_sound", cfg.moh_sound, sizeof(cfg.moh_sound), "");
        json_str(it, "record_mode", cfg.record_mode,
                 sizeof(cfg.record_mode), "mix");

        if (conf_room_upsert(m, &cfg) != NSBC_OK) {
            if (err && errsz)
                snprintf(err, errsz, "room '%s' add failed (capacity)", cfg.name);
            cJSON_Delete(root);
            return NSBC_NOSPC;
        }
        if (n_seen < CONF_ROOM_CAP) {
            snprintf(seen[n_seen], CONF_NAME_MAX, "%s", cfg.name);
            ++n_seen;
        }
        ++n;
        conf_engine_set_mix_mode(cfg.tenant, cfg.name, cfg.mix_mode);
        (void)conf_engine_set_video(cfg.tenant, cfg.name, cfg.video,
                                    cfg.video_mode, cfg.video_codec,
                                    cfg.layout);
        /* 诊断：核心侧实际生效的房间参数（video=0 时会议 answer 会被
         * conf_sdp_filter 摘掉整个 m=video，终端自然没有视频会话）。 */
        llog(LOG_INFO, "conf",
             "reload room=%s tenant=%s enabled=%d video=%d video_mode=%s "
             "video_codec=%s mix=%d", cfg.name, cfg.tenant, cfg.enabled,
             cfg.video, cfg.video_mode, cfg.video_codec, cfg.mix_mode);
    }
    cJSON_Delete(root);

    /* 全量同步语义：payload 里没有的房间，无成员时删除；有成员时保留
     * （避免配置误删把正在开的会议踢掉），仅打日志。 */
    pthread_mutex_lock(&m->lock);
    for (i = 0; i < m->n_rooms; ++i) {
        conf_room_slot_t *s = &m->rooms[i];
        int found = 0;
        if (!s->used)
            continue;
        for (int k = 0; k < n_seen; ++k) {
            if (strcmp(seen[k], s->cfg.name) == 0) {
                found = 1;
                break;
            }
        }
        if (found)
            continue;
        if (s->n_members == 0) {
            *s = m->rooms[--m->n_rooms];
            --i;
        } else {
            llog(LOG_WARN, "conf",
                 "reload: room '%s' 不在新配置中但仍有 %d 名成员，保留",
                 s->cfg.name, s->n_members);
        }
    }
    pthread_mutex_unlock(&m->lock);

    llog(LOG_INFO, "conf", "conference.reload: %d room(s) applied", n);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* 成员进出                                                            */
/* ------------------------------------------------------------------ */
int conf_room_join(conf_mgr_t *m, const char *tenant, const char *name,
                   const char *ext, const char *pin, void *call_key,
                   int *out_role)
{
    conf_room_slot_t *s;
    conf_member_t *mem = NULL;
    conf_role_t role = CONF_ROLE_GUEST;

    if (!m || !name || !call_key)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, name);
    if (!s) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    if (member_find_locked(m, call_key, NULL)) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_EXISTS;
    }
    if (!s->cfg.enabled) {
        /* 配置保留但停用：不接新的呼入（已在会成员不受影响） */
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    if (s->cfg.locked) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_PERM_DENIED;
    }
    if (s->n_members >= s->cfg.max_members) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOSPC;
    }

    /* 角色：mod_pin → 主持人；pin → 成员；两者都未配置时首位自动主持人。
     * 只配了 mod_pin 的公开房：其余人一律 guest，避免首个普通成员拿到主持人。 */
    {
        int auth_fail = 0;
        if (s->cfg.mod_pin[0] && pin && strcmp(pin, s->cfg.mod_pin) == 0)
            role = CONF_ROLE_MODERATOR;
        else if (s->cfg.pin[0] && pin && strcmp(pin, s->cfg.pin) == 0)
            role = CONF_ROLE_GUEST;
        else if (s->cfg.pin[0])
            auth_fail = 1;
        else if (!s->cfg.mod_pin[0] && s->n_members == 0)
            role = CONF_ROLE_MODERATOR;
        else
            role = CONF_ROLE_GUEST;
        if (auth_fail) {
            pthread_mutex_unlock(&m->lock);
            return NSBC_AUTH;
        }
    }

    for (int i = 0; i < CONF_ROOM_MEMBER_MAX; ++i) {
        if (!s->members[i].used) {
            mem = &s->members[i];
            break;
        }
    }
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOSPC;
    }
    memset(mem, 0, sizeof(*mem));
    snprintf(mem->ext, sizeof(mem->ext), "%s", ext ? ext : "");
    /* mem->room / mem->tenant 与 s->cfg 同属对象 s 的子对象，snprintf 的源和
     * 目标会被 GCC 在 FORTIFY 下判定为可能重叠（-Wrestrict），这里改为定长
     * memcpy 并强制补 '\0'；两边的数组尺寸一致，拷贝长度留一个字节给结尾。 */
    memcpy(mem->room, s->cfg.name, sizeof(mem->room) - 1);
    mem->room[sizeof(mem->room) - 1] = '\0';
    memcpy(mem->tenant, s->cfg.tenant, sizeof(mem->tenant) - 1);
    mem->tenant[sizeof(mem->tenant) - 1] = '\0';
    mem->call_key = call_key;
    mem->role = role;
    mem->joined_ms = nsbc_now_ms();
    mem->last_talk_ms = mem->joined_ms;
    mem->video_pt = -1;
    mem->used = 1;
    ++s->n_members;
    if (out_role)
        *out_role = (int)role;
    {
        int total = s->n_members;
        int announce = s->cfg.announce_join_leave;
        char tenant_c[CONF_TENANT_MAX], room_c[CONF_NAME_MAX];
        char wav[64];
        char extra[96];
        snprintf(tenant_c, sizeof(tenant_c), "%s", s->cfg.tenant);
        snprintf(room_c, sizeof(room_c), "%s", s->cfg.name);
        snprintf(wav, sizeof(wav), "%s", s->cfg.welcome_sound);
        pthread_mutex_unlock(&m->lock);
        llog(LOG_INFO, "conf", "join room=%s ext=%s role=%s members=%d",
             name, ext ? ext : "-",
             role == CONF_ROLE_MODERATOR ? "moderator" : "guest", total);
        snprintf(extra, sizeof(extra), "\"role\":\"%s\",\"members\":%d",
                 role == CONF_ROLE_MODERATOR ? "moderator" : "guest", total);
        conf_event_emit("CONF_MEMBER_JOIN", tenant_c, room_c,
                        ext ? ext : "", extra);
        /* 入会提示音：只支持 8k/mono/PCM16 WAV；配了就走 WAV，
         * 没配时由 conf_engine_attach 播内置双音（保证全场都有提示）。 */
        if (announce && wav[0])
            conf_play_wav(tenant_c, room_c, wav);
    }
    return NSBC_OK;
}

int conf_room_leave(conf_mgr_t *m, void *call_key)
{
    conf_room_slot_t *s = NULL;
    conf_member_t *mem;
    if (!m || !call_key)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, &s);
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    llog(LOG_INFO, "conf", "leave room=%s ext=%s members=%d",
         s->cfg.name, mem->ext, s->n_members - 1);
    {
        char tenant_c[CONF_TENANT_MAX], room_c[CONF_NAME_MAX];
        char ext_c[CONF_EXT_MAX];
        int total = s->n_members - 1;
        snprintf(tenant_c, sizeof(tenant_c), "%s", s->cfg.tenant);
        snprintf(room_c, sizeof(room_c), "%s", s->cfg.name);
        snprintf(ext_c, sizeof(ext_c), "%s", mem->ext);
        memset(mem, 0, sizeof(*mem));
        --s->n_members;
        pthread_mutex_unlock(&m->lock);
        conf_event_emit("CONF_MEMBER_LEAVE", tenant_c, room_c, ext_c, NULL);
        llog(LOG_INFO, "conf", "leave room=%s ext=%s remaining=%d",
             room_c, ext_c, total);
    }
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* DTMF 主持人指令                                                     */
/* ------------------------------------------------------------------ */
int conf_room_dtmf(conf_mgr_t *m, void *call_key, const char *cmd)
{
    conf_room_slot_t *s = NULL;
    conf_member_t *mem;
    int is_mod;

    if (!m || !call_key || !cmd)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, &s);
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    is_mod = (mem->role == CONF_ROLE_MODERATOR);

    if (strcmp(cmd, "*1") == 0) {
        int muted = !mem->muted;
        int vmuted = mem->vmuted;
        int deaf = mem->deaf;
        mem->muted = muted;
        llog(LOG_INFO, "conf", "room=%s ext=%s mute=%d",
             s->cfg.name, mem->ext, muted);
        pthread_mutex_unlock(&m->lock);
        conf_engine_set_member_flags(call_key, muted, vmuted, deaf);
        return NSBC_OK;
    }
    if (strcmp(cmd, "*2") == 0) {
        /* 举手：置 talking 提示位，媒体面下一帧刷新 */
        mem->talking = 1;
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }
    if (strcmp(cmd, "*3") == 0) {
        if (!is_mod) {
            pthread_mutex_unlock(&m->lock);
            return NSBC_PERM_DENIED;
        }
        s->cfg.locked = !s->cfg.locked;
        llog(LOG_INFO, "conf", "room=%s locked=%d", s->cfg.name, s->cfg.locked);
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }
    if (strcmp(cmd, "*4") == 0) {
        int on;
        char room[CONF_NAME_MAX], tenant[CONF_TENANT_MAX];
        if (!is_mod) {
            pthread_mutex_unlock(&m->lock);
            return NSBC_PERM_DENIED;
        }
        s->cfg.record_enabled = !s->cfg.record_enabled;
        on = s->cfg.record_enabled;
        snprintf(room, sizeof(room), "%s", s->cfg.name);
        snprintf(tenant, sizeof(tenant), "%s", s->cfg.tenant);
        pthread_mutex_unlock(&m->lock);
        (void)conf_engine_record(tenant, room, on, NULL);
        llog(LOG_INFO, "conf", "room=%s record=%d", room, on);
        return NSBC_OK;
    }
    pthread_mutex_unlock(&m->lock);
    return NSBC_NOENT;
}

int conf_room_update_media(conf_mgr_t *m, void *call_key, int talking,
                           int video, int floor)
{
    conf_room_slot_t *s = NULL;
    conf_member_t *mem;
    if (!m || !call_key)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, &s);
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    if (talking >= 0) {
        mem->talking = talking;
        if (talking)
            mem->last_talk_ms = nsbc_now_ms();
    }
    if (video >= 0)
        mem->video = video;
    if (floor >= 0)
        mem->floor = floor;
    pthread_mutex_unlock(&m->lock);
    return NSBC_OK;
}

int conf_room_find_call(conf_mgr_t *m, void *call_key, conf_member_t *out)
{
    conf_member_t *mem;
    if (!m || !call_key || !out)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, NULL);
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    *out = *mem;
    pthread_mutex_unlock(&m->lock);
    return NSBC_OK;
}

int conf_member_count(conf_mgr_t *m, const char *tenant, const char *name,
                      int *total, int *moderators)
{
    conf_room_slot_t *s;
    int mods = 0;
    if (!m)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, name);
    if (!s) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    for (int i = 0; i < CONF_MEMBER_MAX; ++i)
        if (s->members[i].used && s->members[i].role == CONF_ROLE_MODERATOR)
            ++mods;
    if (total)
        *total = s->n_members;
    if (moderators)
        *moderators = mods;
    pthread_mutex_unlock(&m->lock);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* 命令渲染                                                            */
/* ------------------------------------------------------------------ */
typedef struct {
    char  *buf;
    size_t cap;
    size_t pos;
} conf_sbuf_t;

static void sb_printf(conf_sbuf_t *b, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

static void sb_printf(conf_sbuf_t *b, const char *fmt, ...)
{
    va_list ap;
    int n;
    if (!b || !b->buf || b->pos >= b->cap)
        return;
    va_start(ap, fmt);
    n = vsnprintf(b->buf + b->pos, b->cap - b->pos, fmt, ap);
    va_end(ap);
    if (n < 0)
        return;
    if ((size_t)n >= b->cap - b->pos)
        b->pos = b->cap - 1;
    else
        b->pos += (size_t)n;
}

static const char *role_name(const conf_member_t *m)
{
    if (!m)
        return "-";
    return m->role == CONF_ROLE_MODERATOR ? "moderator"
         : (m->role == CONF_ROLE_GUEST ? "guest" : "listener");
}

static void render_members(conf_sbuf_t *b, conf_room_slot_t *s)
{
    uint64_t now = nsbc_now_ms();
    sb_printf(b,
              "room=%s tenant=%s members=%d/%d locked=%d mix=%s video=%s "
              "room_type=%s caps=%d layout=%s mcu_cap=%d\n",
              s->cfg.name, s->cfg.tenant, s->n_members, s->cfg.max_members,
              s->cfg.locked ? 1 : 0,
              s->cfg.mix_mode == 2 ? "all" : "single-talker",
              s->cfg.video ? s->cfg.video_mode : "off",
              conf_room_type_name(&s->cfg), conf_engine_video_caps(),
              s->cfg.layout, conf_engine_mcu_capacity());
    sb_printf(b, "%-3s %-16s %-10s %-6s %-5s %-6s %-5s %-6s %-9s %s\n",
              "#", "member", "role", "mute", "vid", "floor", "talk", "uptime",
              "last_talk", "call");
    int idx = 0;
    for (int i = 0; i < CONF_MEMBER_MAX; ++i) {
        conf_member_t *mem = &s->members[i];
        char lt[24];
        if (!mem->used)
            continue;
        ++idx;
        if (mem->last_talk_ms)
            snprintf(lt, sizeof(lt), "%llus",
                     (unsigned long long)((now - mem->last_talk_ms) / 1000));
        else
            snprintf(lt, sizeof(lt), "-");
        sb_printf(b, "%-3d %-16s %-10s %-6s %-5s %-6s %-5s %-6llus %-9s %p\n",
                  idx, mem->ext[0] ? mem->ext : "-", role_name(mem),
                  mem->muted ? "yes" : "no",
                  mem->vmuted ? "no" : (mem->video ? "yes" : "-"),
                  mem->floor ? "yes" : "no",
                  mem->talking ? "yes" : "no",
                  (unsigned long long)((now - mem->joined_ms) / 1000),
                  lt, mem->call_key);
    }
    if (idx == 0)
        sb_printf(b, "(no members)\n");
}

/* JSON 字符串转义（ext 可能是 SIP URI，含引号/反斜杠时不能裸拼） */
static void json_escape_into(char *dst, size_t cap, const char *src)
{
    size_t o = 0;
    if (!dst || cap == 0)
        return;
    for (const char *p = src ? src : ""; *p && o + 2 < cap; ++p) {
        if (*p == '"' || *p == '\\')
            dst[o++] = '\\';
        if ((unsigned char)*p < 0x20)
            continue;
        dst[o++] = *p;
    }
    dst[o] = '\0';
}

static void render_members_json(conf_sbuf_t *b, conf_room_slot_t *s)
{
    uint64_t now = nsbc_now_ms();
    int idx = 0;
    sb_printf(b, "{\"room\":\"%s\",\"members\":[", s->cfg.name);
    for (int i = 0; i < CONF_MEMBER_MAX; ++i) {
        conf_member_t *mem = &s->members[i];
        char ext[CONF_EXT_MAX * 2];
        if (!mem->used)
            continue;
        ++idx;
        json_escape_into(ext, sizeof(ext), mem->ext);
        sb_printf(b,
                  "%s{\"id\":%d,\"ext\":\"%s\",\"role\":\"%s\",\"muted\":%s,"
                  "\"video\":%d,\"floor\":%d,\"talking\":%d,"
                  "\"uptime_s\":%llu,\"last_talk_s\":%llu}",
                  idx > 1 ? "," : "", idx, ext, role_name(mem),
                  mem->muted ? "true" : "false", mem->video ? 1 : 0,
                  mem->floor ? 1 : 0, mem->talking ? 1 : 0,
                  (unsigned long long)((now - mem->joined_ms) / 1000),
                  mem->last_talk_ms
                      ? (unsigned long long)((now - mem->last_talk_ms) / 1000)
                      : 0ULL);
    }
    sb_printf(b, "],\"count\":%d}\n", idx);
}

static void render_summary(conf_sbuf_t *b, conf_room_slot_t *s)
{
    int mods = 0;
    for (int i = 0; i < CONF_MEMBER_MAX; ++i) {
        if (s->members[i].used && s->members[i].role == CONF_ROLE_MODERATOR)
            ++mods;
    }
    sb_printf(b,
              "room=%s members=%d/%d moderators=%d locked=%d mix=%s video=%s "
              "room_type=%s caps=%d layout=%s mcu_cap=%d\n",
              s->cfg.name, s->n_members, s->cfg.max_members, mods,
              s->cfg.locked ? 1 : 0,
              s->cfg.mix_mode == 2 ? "all" : "single-talker",
              s->cfg.video ? s->cfg.video_mode : "off",
              conf_room_type_name(&s->cfg), conf_engine_video_caps(),
              s->cfg.layout, conf_engine_mcu_capacity());
}

/* 成员定位：支持 ext / "#N"（1-based 序号）/ "all" */
#define CONF_TARGET_MAX 64
typedef struct {
    void *call_key;
    char  ext[CONF_EXT_MAX];
    int   role;
    int   muted;
    int   vmuted;
    int   deaf;
} conf_target_t;

static int collect_targets(conf_room_slot_t *s, const char *who,
                           conf_target_t *out, int cap)
{
    int n = 0;
    int want_all = (who && strcmp(who, "all") == 0);
    int want_idx = (who && who[0] == '#') ? atoi(who + 1) : 0;
    int idx = 0;

    for (int i = 0; i < CONF_MEMBER_MAX; ++i) {
        conf_member_t *mem = &s->members[i];
        if (!mem->used)
            continue;
        ++idx;
        if (!want_all) {
            if (want_idx > 0) {
                if (idx != want_idx)
                    continue;
            } else if (!who || strcasecmp(mem->ext, who) != 0) {
                continue;
            }
        }
        if (n < cap) {
            out[n].call_key = mem->call_key;
            snprintf(out[n].ext, sizeof(out[n].ext), "%s", mem->ext);
            out[n].role = (int)mem->role;
            ++n;
        }
    }
    return n;
}

static int cmd_member_flags(conf_mgr_t *m, const char *tenant,
                            const char *room, const char *who,
                            const char *verb, char *out, size_t outsz)
{
    conf_room_slot_t *s;
    conf_target_t targets[CONF_TARGET_MAX];
    int n, rc = NSBC_OK;
    conf_sbuf_t b = { out, outsz, 0 };

    (void)tenant;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, room);
    if (!s) {
        pthread_mutex_unlock(&m->lock);
        snprintf(out, outsz, "ERR room not found: %s\n", room);
        return NSBC_NOENT;
    }
    n = collect_targets(s, who, targets, CONF_TARGET_MAX);
    if (n == 0) {
        pthread_mutex_unlock(&m->lock);
        snprintf(out, outsz, "ERR member not found: %s\n", who ? who : "");
        return NSBC_NOENT;
    }
    for (int i = 0; i < n; ++i) {
        for (int j = 0; j < CONF_MEMBER_MAX; ++j) {
            conf_member_t *mem = &s->members[j];
            if (!mem->used || mem->call_key != targets[i].call_key)
                continue;
            if (strcmp(verb, "mute") == 0)
                mem->muted = 1;
            else if (strcmp(verb, "unmute") == 0)
                mem->muted = 0;
            else if (strcmp(verb, "vmute") == 0)
                mem->vmuted = 1;
            else if (strcmp(verb, "vunmute") == 0 ||
                     strcmp(verb, "unvmute") == 0)
                mem->vmuted = 0;
            else if (strcmp(verb, "deaf") == 0)
                mem->deaf = 1;
            else if (strcmp(verb, "undeaf") == 0)
                mem->deaf = 0;
            else if (strcmp(verb, "set_moderator") == 0) {
                /* 主持人唯一：同房间其他主持人立即降为 guest，
                 * 与 FreeSWITCH set_moderator 语义一致。 */
                for (int k = 0; k < CONF_ROOM_MEMBER_MAX; ++k) {
                    conf_member_t *o = &s->members[k];
                    if (o->used && o != mem && o->role == CONF_ROLE_MODERATOR)
                        o->role = CONF_ROLE_GUEST;
                }
                mem->role = CONF_ROLE_MODERATOR;
            }
            else if (strcmp(verb, "unset_moderator") == 0)
                mem->role = CONF_ROLE_GUEST;
            else {
                rc = NSBC_INVAL;
                break;
            }
            targets[i].muted = mem->muted;
            targets[i].vmuted = mem->vmuted;
            targets[i].deaf = mem->deaf;
            sb_printf(&b, "OK %s %s %s\n", verb,
                      mem->ext[0] ? mem->ext : "-", s->cfg.name);
            break;
        }
    }
    pthread_mutex_unlock(&m->lock);
    /* 锁外同步到媒体面（避免 conf→engine 反序取锁）+ 发事件 */
    for (int i = 0; i < n; ++i) {
        conf_engine_set_member_flags(targets[i].call_key, targets[i].muted,
                                     targets[i].vmuted, targets[i].deaf);
        if (strcmp(verb, "mute") == 0 || strcmp(verb, "unmute") == 0) {
            char extra[48];
            snprintf(extra, sizeof(extra), "\"muted\":%d", targets[i].muted);
            conf_event_emit("CONF_MUTE", NULL, room, targets[i].ext, extra);
        } else if (strcmp(verb, "set_moderator") == 0) {
            conf_event_emit("CONF_MODERATOR", NULL, room, targets[i].ext, NULL);
        }
    }
    if (rc != NSBC_OK && b.pos == 0)
        sb_printf(&b, "ERR unknown verb %s\n", verb);
    return rc;
}

/* 房间类型（UI 语义层）：voice=纯语音 / sfu=单源转发 / mcu=合屏。
 * 内部仍以 video + video_mode 落库，避免两套字段不一致。 */
static const char *conf_room_type_name(const conf_room_t *cfg)
{
    if (!cfg)
        return "voice";
    if (!cfg->video || strcasecmp(cfg->video_mode, "none") == 0)
        return "voice";
    if (strcasecmp(cfg->video_mode, "layout") == 0 ||
        strcasecmp(cfg->video_mode, "mcu") == 0)
        return "mcu";
    return "sfu";
}

/* voice/sfu/mcu → video + video_mode；floor 作为 sfu 的选源策略保留 */
static int conf_room_type_apply(conf_room_t *cfg, const char *val)
{
    if (!cfg || !val)
        return NSBC_INVAL;
    if (strcasecmp(val, "voice") == 0 || strcasecmp(val, "audio") == 0 ||
        strcasecmp(val, "off") == 0 || strcasecmp(val, "none") == 0 ||
        strcmp(val, "0") == 0) {
        cfg->video = 0;
        snprintf(cfg->video_mode, sizeof(cfg->video_mode), "none");
        return NSBC_OK;
    }
    if (strcasecmp(val, "mcu") == 0 || strcasecmp(val, "layout") == 0) {
        cfg->video = 1;
        snprintf(cfg->video_mode, sizeof(cfg->video_mode), "layout");
        return NSBC_OK;
    }
    if (strcasecmp(val, "sfu") == 0) {
        cfg->video = 1;
        snprintf(cfg->video_mode, sizeof(cfg->video_mode), "sfu");
        return NSBC_OK;
    }
    if (strcasecmp(val, "floor") == 0) {
        cfg->video = 1;
        snprintf(cfg->video_mode, sizeof(cfg->video_mode), "floor");
        return NSBC_OK;
    }
    if (strcasecmp(val, "on") == 0 || strcmp(val, "1") == 0) {
        cfg->video = 1;
        snprintf(cfg->video_mode, sizeof(cfg->video_mode), "sfu");
        return NSBC_OK;
    }
    return NSBC_INVAL;
}

static int cmd_get(conf_room_slot_t *s, const char *key, char *out,
                   size_t outsz)
{
    if (!s) {
        snprintf(out, outsz, "ERR\n");
        return NSBC_NOENT;
    }
    if (!key || strcmp(key, "count") == 0) {
        snprintf(out, outsz, "%d\n", s->n_members);
    } else if (strcmp(key, "locked") == 0) {
        snprintf(out, outsz, "%d\n", s->cfg.locked ? 1 : 0);
    } else if (strcmp(key, "pin") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.pin[0] ? "set" : "none");
    } else if (strcmp(key, "mod_pin") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.mod_pin[0] ? "set" : "none");
    } else if (strcmp(key, "room_type") == 0 || strcmp(key, "type") == 0) {
        snprintf(out, outsz, "%s\n", conf_room_type_name(&s->cfg));
    } else if (strcmp(key, "video_caps") == 0 || strcmp(key, "caps") == 0) {
        int caps = conf_engine_video_caps();
        snprintf(out, outsz, "sfu=%d mcu=%d\n",
                 (caps & CONF_VIDEO_CAP_SFU) ? 1 : 0,
                 (caps & CONF_VIDEO_CAP_MCU) ? 1 : 0);
    } else if (strcmp(key, "video") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.video ? s->cfg.video_mode : "off");
    } else if (strcmp(key, "mix") == 0 || strcmp(key, "mix_mode") == 0) {
        snprintf(out, outsz, "%s\n",
                 s->cfg.mix_mode == 2 ? "all" : "single-talker");
    } else if (strcmp(key, "max_members") == 0) {
        snprintf(out, outsz, "%d\n", s->cfg.max_members);
    } else if (strcmp(key, "layout") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.layout);
    } else if (strcmp(key, "video_codec") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.video_codec);
    } else if (strcmp(key, "enabled") == 0) {
        snprintf(out, outsz, "%d\n", s->cfg.enabled);
    } else if (strcmp(key, "display_name") == 0) {
        snprintf(out, outsz, "%s\n", s->cfg.display_name);
    } else if (strcmp(key, "record") == 0) {
        snprintf(out, outsz, "%d\n", s->cfg.record_enabled);
    } else if (strcmp(key, "codecs") == 0) {
        snprintf(out, outsz, "%s\n",
                 s->cfg.audio_codecs[0] ? s->cfg.audio_codecs : "PCMA,PCMU");
    } else {
        snprintf(out, outsz, "ERR unknown key: %s\n", key);
        return NSBC_NOENT;
    }
    return NSBC_OK;
}

static int cmd_set(conf_mgr_t *m, const char *tenant, const char *room,
                   const char *key, const char *val, char *out, size_t outsz)
{
    conf_room_slot_t *s;
    if (!key || !val) {
        snprintf(out, outsz, "ERR usage: conference <url> set <key> <value>\n");
        return NSBC_INVAL;
    }
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, room);
    if (!s) {
        pthread_mutex_unlock(&m->lock);
        snprintf(out, outsz, "ERR room not found: %s\n", room);
        return NSBC_NOENT;
    }
    int old_video = s->cfg.video;
    char old_mode[8];
    snprintf(old_mode, sizeof(old_mode), "%s", s->cfg.video_mode);
    if (strcmp(key, "max_members") == 0) {
        int v = atoi(val);
        if (v <= 0 || v > CONF_ROOM_MEMBER_MAX) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR max_members range 1..%d\n",
                     CONF_ROOM_MEMBER_MAX);
            return NSBC_INVAL;
        }
        s->cfg.max_members = v;
    } else if (strcmp(key, "pin") == 0 || strcmp(key, "mod_pin") == 0) {
        char *dst = (strcmp(key, "pin") == 0) ? s->cfg.pin : s->cfg.mod_pin;
        size_t cap = sizeof(s->cfg.pin);
        if (strcmp(val, "-") == 0 || strcmp(val, "none") == 0)
            dst[0] = '\0';
        else
            snprintf(dst, cap, "%s", val);
    } else if (strcmp(key, "layout") == 0) {
        if (strcmp(val, "grid-2x2") != 0 && strcmp(val, "grid-3x3") != 0 &&
            strcmp(val, "1+5") != 0 && strcmp(val, "speaker") != 0) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz,
                     "ERR layout must be grid-2x2|grid-3x3|1+5|speaker\n");
            return NSBC_INVAL;
        }
        snprintf(s->cfg.layout, sizeof(s->cfg.layout), "%s", val);
    } else if (strcmp(key, "video_codec") == 0) {
        if (strcmp(val, "h264") != 0 && strcmp(val, "h265") != 0 &&
            strcmp(val, "vp8") != 0 && strcmp(val, "vp9") != 0) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR video_codec must be h264|h265|vp8|vp9\n");
            return NSBC_INVAL;
        }
        snprintf(s->cfg.video_codec, sizeof(s->cfg.video_codec), "%s", val);
    } else if (strcmp(key, "display_name") == 0) {
        snprintf(s->cfg.display_name, sizeof(s->cfg.display_name), "%s", val);
    } else if (strcmp(key, "enabled") == 0) {
        s->cfg.enabled = atoi(val) ? 1 : 0;
    } else if (strcmp(key, "mix_mode") == 0 || strcmp(key, "mix") == 0) {
        /* all/2=全员混音；single/1/0=单讲者（0 为历史默认值，语义同单讲者） */
        s->cfg.mix_mode =
            (strcmp(val, "all") == 0 || strcmp(val, "2") == 0) ? 2 : 1;
    } else if (strcmp(key, "room_type") == 0) {
        conf_room_t tmp = s->cfg;
        if (conf_room_type_apply(&tmp, val) != NSBC_OK) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room_type must be voice|sfu|mcu\n");
            return NSBC_INVAL;
        }
        if (tmp.video && strcasecmp(tmp.video_mode, "layout") == 0 &&
            !(conf_engine_video_caps() & CONF_VIDEO_CAP_MCU)) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz,
                     "ERR mcu unavailable: FFmpeg (mod_av + encoder) not loaded\n");
            return NSBC_NOTSUP;
        }
        s->cfg.video = tmp.video;
        snprintf(s->cfg.video_mode, sizeof(s->cfg.video_mode), "%s",
                 tmp.video_mode);
    } else if (strcmp(key, "video") == 0) {
        conf_room_t tmp = s->cfg;
        /* 兼容旧取值，同时接受 UI 的房间类型别名（voice/mcu） */
        if (conf_room_type_apply(&tmp, val) != NSBC_OK) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz,
                     "ERR video must be off|sfu|floor|mcu|voice\n");
            return NSBC_INVAL;
        }
        if (tmp.video && strcasecmp(tmp.video_mode, "layout") == 0 &&
            !(conf_engine_video_caps() & CONF_VIDEO_CAP_MCU)) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz,
                     "ERR mcu unavailable: FFmpeg (mod_av + encoder) not loaded\n");
            return NSBC_NOTSUP;
        }
        s->cfg.video = tmp.video;
        snprintf(s->cfg.video_mode, sizeof(s->cfg.video_mode), "%s",
                 tmp.video_mode);
    } else if (strcmp(key, "announce") == 0) {
        s->cfg.announce_join_leave = atoi(val) ? 1 : 0;
    } else if (strcmp(key, "locked") == 0) {
        s->cfg.locked = atoi(val) ? 1 : 0;
    } else {
        pthread_mutex_unlock(&m->lock);
        snprintf(out, outsz, "ERR unknown/readonly key: %s\n", key);
        return NSBC_INVAL;
    }
    {
        char t[CONF_TENANT_MAX], r[CONF_NAME_MAX], vm[8], vc[8], lay[16];
        char rt[8];
        int mode = s->cfg.mix_mode;
        int video = s->cfg.video;
        int rc;
        int is_type = (strcmp(key, "room_type") == 0 ||
                       strcmp(key, "video") == 0);

        snprintf(t, sizeof(t), "%s", s->cfg.tenant);
        snprintf(r, sizeof(r), "%s", s->cfg.name);
        snprintf(vm, sizeof(vm), "%s", s->cfg.video_mode);
        snprintf(vc, sizeof(vc), "%s", s->cfg.video_codec);
        snprintf(lay, sizeof(lay), "%s", s->cfg.layout);
        snprintf(rt, sizeof(rt), "%s", conf_room_type_name(&s->cfg));
        pthread_mutex_unlock(&m->lock);

        conf_engine_set_mix_mode(t, r, mode);
        /* 运行时切换：不断呼叫、不改 SDP（仅无活跃引擎房间时返回 NOENT）。
         * 用 set_video_ex 拿"实际生效"类型：房间里有视频的成员超过布局格子
         * 数（speaker=1/1+5=6/grid-2x2=4/grid-3x3=9）时引擎会降级 sfu，
         * 配置必须跟着改，否则下次 reload 又回到跑不动的 mcu。 */
        {
            char eff[16];
            snprintf(eff, sizeof(eff), "%s", rt);
            rc = conf_engine_set_video_ex(t, r, video, vm, vc, lay,
                                          eff, sizeof(eff));
            if (rc == NSBC_OK && is_type && eff[0] && strcmp(eff, rt) != 0) {
                pthread_mutex_lock(&m->lock);
                s = room_find_locked(m, tenant, room);
                if (s)
                    (void)conf_room_type_apply(&s->cfg, eff);
                pthread_mutex_unlock(&m->lock);
                llog(LOG_WARN, "conf",
                     "room_type requested=%s effective=%s (capacity/capability "
                     "downgrade, config synced)", rt, eff);
                snprintf(rt, sizeof(rt), "%s", eff);
            }
        }
        if (is_type && rc == NSBC_NOTSUP) {
            /* MCU 初始化失败：回滚配置并恢复旧视频面，绝不假装成功 */
            pthread_mutex_lock(&m->lock);
            s = room_find_locked(m, tenant, room);
            if (s) {
                s->cfg.video = old_video;
                snprintf(s->cfg.video_mode, sizeof(s->cfg.video_mode), "%s",
                         old_mode);
                snprintf(vc, sizeof(vc), "%s", s->cfg.video_codec);
                snprintf(lay, sizeof(lay), "%s", s->cfg.layout);
            }
            pthread_mutex_unlock(&m->lock);
            (void)conf_engine_set_video(t, r, old_video, old_mode, vc, lay);
            snprintf(out, outsz,
                     "ERR mcu unavailable: encoder init failed (kept %s)\n",
                     old_mode);
            return NSBC_NOTSUP;
        }
        if (is_type) {
            char extra[128];
            snprintf(extra, sizeof(extra),
                     "\"requested\":\"%s\",\"effective\":\"%s\"", val, rt);
            snprintf(out, outsz, "OK room_type=%s effective=%s\n", rt, rt);
            conf_event_emit("CONF_ROOM_TYPE", t, r, rt, extra);
        } else {
            snprintf(out, outsz, "OK set %s=%s\n", key, val);
        }
    }
    return NSBC_OK;
}

/* 动作型命令：锁内快照 call_key，锁外执行（避免 b2b_terminate 回调取锁） */
typedef struct {
    void *call_key;
    char  room[CONF_NAME_MAX];
    char  tenant[CONF_TENANT_MAX];
} conf_action_t;

static int run_actions(conf_mgr_t *m, conf_action_t *acts, int n,
                       const char *verb, const char *arg)
{
    int ok = 0;
    for (int i = 0; i < n; ++i) {
        if (strcmp(verb, "kick") == 0 || strcmp(verb, "hup") == 0) {
            if (conf_engine_kick(acts[i].call_key, 486) == NSBC_OK)
                ++ok;
        } else if (strcmp(verb, "floor") == 0) {
            /* floor 由媒体面按说话人决定；显式指定时交给引擎置为固定 floor */
            if (conf_engine_set_floor(acts[i].call_key) == NSBC_OK)
                ++ok;
        } else if (strcmp(verb, "unfloor") == 0) {
            if (conf_engine_set_floor(NULL) == NSBC_OK)
                ++ok;
        }
    }
    (void)m;
    (void)arg;
    return ok;
}

int conf_cmd_exec(conf_mgr_t *m, int argc, char **argv,
                  char *out, size_t outsz)
{
    char room[CONF_NAME_MAX], profile[16], pin[CONF_PIN_MAX];
    const char *url;
    const char *verb;
    conf_sbuf_t b = { out, outsz, 0 };

    if (!m || !out || outsz == 0)
        return NSBC_INVAL;
    out[0] = '\0';
    if (argc < 3) {
        snprintf(out, outsz,
                 "usage: conference <room[@profile][:pin]> <verb> [args]\n"
                 "verbs: list show count get set kick hup mute unmute vmute "
                 "vunmute unvmute deaf undeaf set_moderator unset_moderator lock "
                 "unlock record floor unfloor dial transfer destroy\n");
        return NSBC_INVAL;
    }
    url = argv[1];
    verb = argv[2];
    if (conf_url_parse(url, room, sizeof(room), profile, sizeof(profile),
                       pin, sizeof(pin)) != NSBC_OK) {
        snprintf(out, outsz, "ERR invalid conference url: %s\n", url);
        return NSBC_INVAL;
    }

    if (strcmp(verb, "dial") == 0) {
        char err[128];
        const char *uri;
        const char *role = "guest";
        int ai = 3;

        /* 兼容两种写法：
         *   conference <url> dial <sip-uri> [role]
         *   conference <url> dial uri <sip-uri> [role=moderator]（event_client） */
        if (argc >= 4 && strcmp(argv[3], "uri") == 0)
            ai = 4;
        uri = (argc > ai) ? argv[ai] : NULL;
        if (argc > ai + 1 && argv[ai + 1][0]) {
            const char *r = argv[ai + 1];
            if (!strncmp(r, "role=", 5))
                r += 5;
            if (strcmp(r, "moderator") == 0 || strcmp(r, "host") == 0)
                role = "moderator";
        }
        if (!uri) {
            snprintf(out, outsz, "ERR usage: conference <url> dial uri <sip-uri> [role]\n");
            return NSBC_INVAL;
        }
        if (!g_conf_dial_fn) {
            snprintf(out, outsz, "ERR dial unavailable (not wired)\n");
            return NSBC_NOTSUP;
        }
        /* 并发保护：每房间同时进行中的外呼上限 8，防止批量外呼打爆端口 */
        if (conf_dial_acquire(NULL, room, 8) != NSBC_OK) {
            snprintf(out, outsz,
                     "ERR too many concurrent dials in %s (limit 8)\n", room);
            return NSBC_AGAIN;
        }
        if (g_conf_dial_fn(g_conf_dial_ud, NULL, room, uri, role,
                           err, sizeof(err)) != NSBC_OK) {
            conf_dial_release(NULL, room);
            snprintf(out, outsz, "ERR dial failed: %s\n", err);
            conf_event_emit("CONF_DIAL_RESULT", NULL, room, uri,
                            "\"ok\":false");
            return NSBC_ERR;
        }
        snprintf(out, outsz, "OK dialing %s into %s (result via CONF_DIAL_RESULT)\n",
                 uri, room);
        return NSBC_OK;
    }

    if (strcmp(verb, "record") == 0) {
        const char *act = (argc >= 4) ? argv[3] : "start";
        int on = (strcmp(act, "stop") == 0) ? 0 : 1;
        const char *path = (argc >= 5) ? argv[4] : NULL;
        conf_room_slot_t *s;
        char tenant[CONF_TENANT_MAX];
        int rc;
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        if (!s) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return NSBC_NOENT;
        }
        snprintf(tenant, sizeof(tenant), "%s", s->cfg.tenant);
        s->cfg.record_enabled = on;
        pthread_mutex_unlock(&m->lock);
        rc = conf_engine_record(tenant, room, on, path);
        if (rc != NSBC_OK) {
            snprintf(out, outsz, "ERR record %s failed rc=%d\n", act, rc);
            return rc;
        }
        snprintf(out, outsz, "OK record %s %s\n", act, room);
        return NSBC_OK;
    }

    if (strcmp(verb, "lock") == 0 || strcmp(verb, "unlock") == 0) {
        conf_room_slot_t *s;
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        if (!s) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return NSBC_NOENT;
        }
        s->cfg.locked = (strcmp(verb, "lock") == 0);
        snprintf(out, outsz, "OK %s %s\n", verb, room);
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }

    if (strcmp(verb, "destroy") == 0) {
        int rc = conf_room_remove(m, NULL, room);
        if (rc == NSBC_OK) {
            snprintf(out, outsz, "OK destroy %s\n", room);
            return NSBC_OK;
        }
        if (rc == NSBC_AGAIN)
            snprintf(out, outsz, "ERR room %s still has members (kick first)\n", room);
        else
            snprintf(out, outsz, "ERR room not found: %s\n", room);
        return rc;
    }

    if (strcmp(verb, "list") == 0 || strcmp(verb, "show") == 0 ||
        strcmp(verb, "members") == 0) {
        conf_room_slot_t *s;
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        if (!s) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return NSBC_NOENT;
        }
        /* 渲染期间持锁：列表只读，且不能出现边遍历边删成员 */
        {
            const char *fmt = (argc >= 4) ? argv[3] : NULL;
            if (fmt && strcmp(fmt, "json") == 0)
                render_members_json(&b, s);
            else if (fmt && strcmp(fmt, "summary") == 0)
                render_summary(&b, s);
            else
                render_members(&b, s);  /* 默认 / pretty */
        }
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }

    if (strcmp(verb, "count") == 0) {
        int total = 0, mods = 0;
        int rc = conf_member_count(m, NULL, room, &total, &mods);
        if (rc != NSBC_OK) {
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return rc;
        }
        snprintf(out, outsz, "%d\n", total);
        return NSBC_OK;
    }

    if (strcmp(verb, "get") == 0) {
        conf_room_slot_t *s;
        const char *key = (argc >= 4) ? argv[3] : "count";
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        {
            int rc = cmd_get(s, key, out, outsz);
            pthread_mutex_unlock(&m->lock);
            return rc;
        }
    }

    if (strcmp(verb, "set") == 0) {
        return cmd_set(m, NULL, room, (argc >= 4) ? argv[3] : NULL,
                       (argc >= 5) ? argv[4] : NULL, out, outsz);
    }

    if (strcmp(verb, "mute") == 0 || strcmp(verb, "unmute") == 0 ||
        strcmp(verb, "vmute") == 0 || strcmp(verb, "vunmute") == 0 ||
        strcmp(verb, "unvmute") == 0 ||
        strcmp(verb, "deaf") == 0 || strcmp(verb, "undeaf") == 0 ||
        strcmp(verb, "set_moderator") == 0 ||
        strcmp(verb, "unset_moderator") == 0) {
        return cmd_member_flags(m, NULL, room, (argc >= 4) ? argv[3] : "all",
                                verb, out, outsz);
    }

    if (strcmp(verb, "transfer") == 0) {
        /* 换会议：成员不挂断，媒体腿迁移到目标房间（FreeSWITCH transfer 语义） */
        const char *who = (argc >= 4) ? argv[3] : NULL;
        const char *dest = (argc >= 5) ? argv[4] : NULL;
        char dst_room[CONF_NAME_MAX], dst_prof[16], dst_pin[CONF_PIN_MAX];
        void *keys[CONF_TARGET_MAX];
        int n = 0, ok = 0;
        conf_room_slot_t *s;

        if (!who || !dest) {
            snprintf(out, outsz,
                     "ERR usage: conference <url> transfer <member> <conference_url>\n");
            return NSBC_INVAL;
        }
        if (conf_url_parse(dest, dst_room, sizeof(dst_room), dst_prof,
                           sizeof(dst_prof), dst_pin, sizeof(dst_pin)) != NSBC_OK) {
            snprintf(out, outsz, "ERR invalid destination conference: %s\n", dest);
            return NSBC_INVAL;
        }
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        if (!s) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return NSBC_NOENT;
        }
        {
            conf_target_t t[CONF_TARGET_MAX];
            int tn = collect_targets(s, who, t, CONF_TARGET_MAX);
            for (int i = 0; i < tn && n < CONF_TARGET_MAX; ++i)
                keys[n++] = t[i].call_key;
        }
        pthread_mutex_unlock(&m->lock);
        if (n == 0) {
            snprintf(out, outsz, "ERR member not found: %s\n", who);
            return NSBC_NOENT;
        }
        for (int i = 0; i < n; ++i) {
            if (conf_room_transfer(m, keys[i], dst_room) == NSBC_OK)
                ++ok;
        }
        if (ok == 0) {
            snprintf(out, outsz,
                     "ERR transfer failed (dest %s missing/disabled/locked/full)\n",
                     dst_room);
            return NSBC_ERR;
        }
        snprintf(out, outsz, "OK transfer %d member(s) %s -> %s\n",
                 ok, room, dst_room);
        return NSBC_OK;
    }

    if (strcmp(verb, "floor") == 0 &&
        (argc < 4 || strcmp(argv[3], "none") == 0 ||
         strcmp(argv[3], "-") == 0)) {
        /* floor none：取消显式 floor，恢复自动跟随说话人 */
        if (conf_engine_set_floor(NULL) != NSBC_OK) {
            snprintf(out, outsz, "ERR floor none failed\n");
            return NSBC_ERR;
        }
        snprintf(out, outsz, "OK floor none %s\n", room);
        return NSBC_OK;
    }

    if (strcmp(verb, "kick") == 0 || strcmp(verb, "hup") == 0 ||
        strcmp(verb, "floor") == 0 || strcmp(verb, "unfloor") == 0) {
        conf_action_t acts[CONF_TARGET_MAX];
        const char *who = (argc >= 4) ? argv[3] : "all";
        const char *arg = (argc >= 5) ? argv[4] : NULL;
        int n = 0;
        conf_room_slot_t *s;
        pthread_mutex_lock(&m->lock);
        s = room_find_locked(m, NULL, room);
        if (!s) {
            pthread_mutex_unlock(&m->lock);
            snprintf(out, outsz, "ERR room not found: %s\n", room);
            return NSBC_NOENT;
        }
        if (strcmp(verb, "unfloor") == 0) {
            acts[n].call_key = NULL;
            snprintf(acts[n].room, sizeof(acts[n].room), "%s", room);
            snprintf(acts[n].tenant, sizeof(acts[n].tenant), "%s", s->cfg.tenant);
            ++n;
        } else {
            conf_target_t t[CONF_TARGET_MAX];
            int tn = collect_targets(s, who, t, CONF_TARGET_MAX);
            for (int i = 0; i < tn && n < CONF_TARGET_MAX; ++i) {
                acts[n].call_key = t[i].call_key;
                snprintf(acts[n].room, sizeof(acts[n].room), "%s", room);
                snprintf(acts[n].tenant, sizeof(acts[n].tenant), "%s", s->cfg.tenant);
                ++n;
            }
        }
        pthread_mutex_unlock(&m->lock);
        if (n == 0) {
            snprintf(out, outsz, "ERR member not found: %s\n", who);
            return NSBC_NOENT;
        }
        if (run_actions(m, acts, n, verb, arg) == 0) {
            snprintf(out, outsz, "ERR %s failed\n", verb);
            return NSBC_ERR;
        }
        snprintf(out, outsz, "OK %s %d member(s) in %s\n", verb, n, room);
        return NSBC_OK;
    }

    snprintf(out, outsz, "ERR unknown verb: %s\n", verb);
    return NSBC_NOENT;
}

/* ------------------------------------------------------------------ */
/* 事件 / 提示音 / 外呼并发 / 主持人唯一性 / 换会议                   */
/* ------------------------------------------------------------------ */

void conf_event_emit(const char *type, const char *tenant, const char *room,
                     const char *ext, const char *extra)
{
    char payload[640];
    if (!type || !type[0])
        return;
    /* 订阅名统一为 CONFERENCE（等价 FreeSWITCH 的 conference topic），
     * 具体动作在 payload.event，订阅方可用 "*" 或 "CONFERENCE" 收到全部。 */
    snprintf(payload, sizeof(payload),
             "{\"event\":\"%s\",\"tenant\":\"%s\",\"room\":\"%s\","
             "\"ext\":\"%s\"%s%s}",
             type, tenant ? tenant : "", room ? room : "", ext ? ext : "",
             (extra && extra[0]) ? "," : "", (extra && extra[0]) ? extra : "");
    (void)nsbc_event_push("CONFERENCE", payload);
}

static long conf_le32(const uint8_t *p)
{
    return (long)p[0] | ((long)p[1] << 8) | ((long)p[2] << 16) |
           ((long)p[3] << 24);
}

/* 读 8k/mono/PCM16 WAV → 注入房间提示音。
 * 只接受目标格式，不在这里做重采样（避免控制面出现第三方依赖）。 */
static void conf_play_wav(const char *tenant, const char *room,
                          const char *path)
{
    FILE *f;
    uint8_t hdr[12];
    long fmt = 0, ch = 0, rate = 0, bits = 0, data_sz = -1;
    long fsz;
    int16_t *pcm;
    size_t n;

    if (!tenant || !room || !path || !path[0])
        return;
    f = fopen(path, "rb");
    if (!f) {
        llog(LOG_WARN, "conf", "prompt open failed: %s", path);
        return;
    }
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 ||
        memcmp(hdr + 8, "WAVE", 4) != 0) {
        fclose(f);
        llog(LOG_WARN, "conf", "prompt not RIFF/WAVE: %s", path);
        return;
    }
    /* 顺序扫描 chunk，兼容带 LIST/fact 扩展块的 WAV */
    for (;;) {
        uint8_t ch_hdr[8];
        uint8_t body[16];
        long sz;
        if (fread(ch_hdr, 1, 8, f) != 8)
            break;
        sz = conf_le32(ch_hdr + 4);
        if (memcmp(ch_hdr, "fmt ", 4) == 0) {
            if (sz < 16 || fread(body, 1, 16, f) != 16)
                break;
            fmt   = (long)body[0] | ((long)body[1] << 8);
            ch    = (long)body[2] | ((long)body[3] << 8);
            rate  = conf_le32(body + 4);
            bits  = (long)body[14] | ((long)body[15] << 8);
            if (sz > 16)
                fseek(f, sz - 16, SEEK_CUR);
        } else if (memcmp(ch_hdr, "data", 4) == 0) {
            data_sz = sz;
            break;
        } else {
            if (fseek(f, sz, SEEK_CUR) != 0)
                break;
        }
    }
    if (fmt != 1 || ch != 1 || rate != 8000 || bits != 16 || data_sz <= 0) {
        fclose(f);
        llog(LOG_WARN, "conf",
             "prompt rejected (need PCM16/8k/mono): %s fmt=%ld ch=%ld rate=%ld bits=%ld",
             path, fmt, ch, rate, bits);
        return;
    }
    fsz = data_sz;
    if (fsz > 8000L * 2 * 20)  /* 上限 20 秒，防止误配超长文件 */
        fsz = 8000L * 2 * 20;
    n = (size_t)fsz / sizeof(int16_t);
    pcm = (int16_t *)malloc(n * sizeof(int16_t));
    if (!pcm || fread(pcm, sizeof(int16_t), n, f) != n) {
        free(pcm);
        fclose(f);
        llog(LOG_WARN, "conf", "prompt read failed: %s", path);
        return;
    }
    fclose(f);
    (void)conf_engine_play_prompt(tenant, room, pcm, n);
    free(pcm);
}

int conf_dial_acquire(const char *tenant, const char *room, int limit)
{
    conf_mgr_t *m = conf_global();
    conf_room_slot_t *s;
    int rc = NSBC_NOENT;
    if (limit <= 0)
        limit = 8;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, room);
    if (s) {
        if (s->n_dialing >= limit) {
            rc = NSBC_AGAIN;
        } else {
            ++s->n_dialing;
            rc = NSBC_OK;
        }
    }
    pthread_mutex_unlock(&m->lock);
    return rc;
}

void conf_dial_release(const char *tenant, const char *room)
{
    conf_mgr_t *m = conf_global();
    conf_room_slot_t *s;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, room);
    if (s && s->n_dialing > 0)
        --s->n_dialing;
    pthread_mutex_unlock(&m->lock);
}

int conf_room_set_moderator(conf_mgr_t *m, const char *tenant,
                            const char *room, void *call_key)
{
    conf_room_slot_t *s;
    conf_member_t *target = NULL;
    int demoted = 0;
    char ext_c[CONF_EXT_MAX] = "";
    char tenant_c[CONF_TENANT_MAX], room_c[CONF_NAME_MAX];
    char extra[160];

    if (!m || !room || !call_key)
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    s = room_find_locked(m, tenant, room);
    if (!s) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    for (int i = 0; i < CONF_ROOM_MEMBER_MAX; ++i) {
        if (s->members[i].used && s->members[i].call_key == call_key) {
            target = &s->members[i];
            break;
        }
    }
    if (!target) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    /* 主持人唯一：先把其他人降级，再把目标提升 */
    for (int i = 0; i < CONF_ROOM_MEMBER_MAX; ++i) {
        conf_member_t *mem = &s->members[i];
        if (!mem->used || mem == target)
            continue;
        if (mem->role == CONF_ROLE_MODERATOR) {
            mem->role = CONF_ROLE_GUEST;
            ++demoted;
        }
    }
    target->role = CONF_ROLE_MODERATOR;
    snprintf(ext_c, sizeof(ext_c), "%s", target->ext);
    snprintf(tenant_c, sizeof(tenant_c), "%s", s->cfg.tenant);
    snprintf(room_c, sizeof(room_c), "%s", s->cfg.name);
    pthread_mutex_unlock(&m->lock);

    snprintf(extra, sizeof(extra), "\"new_ext\":\"%s\",\"demoted\":%d",
             ext_c, demoted);
    conf_event_emit("CONF_MODERATOR", tenant_c, room_c, ext_c, extra);
    llog(LOG_INFO, "conf", "room=%s set_moderator ext=%s demoted=%d",
         room_c, ext_c, demoted);
    return demoted;
}

int conf_room_transfer(conf_mgr_t *m, void *call_key, const char *target_room)
{
    conf_room_slot_t *from = NULL, *to = NULL;
    conf_member_t *mem, *dst = NULL;
    char tenant_c[CONF_TENANT_MAX], from_c[CONF_NAME_MAX], to_c[CONF_NAME_MAX];
    char ext_c[CONF_EXT_MAX];
    int rc;

    if (!m || !call_key || !target_room || !target_room[0])
        return NSBC_INVAL;
    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, &from);
    if (!mem) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    snprintf(tenant_c, sizeof(tenant_c), "%s", mem->tenant);
    snprintf(from_c, sizeof(from_c), "%s", from->cfg.name);
    snprintf(ext_c, sizeof(ext_c), "%s", mem->ext);
    to = room_find_locked(m, tenant_c, target_room);
    if (!to) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOENT;
    }
    if (to == from) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_OK;
    }
    if (!to->cfg.enabled || to->cfg.locked ||
        to->n_members >= to->cfg.max_members) {
        pthread_mutex_unlock(&m->lock);
        return to->cfg.locked ? NSBC_PERM_DENIED : NSBC_NOSPC;
    }
    for (int i = 0; i < CONF_ROOM_MEMBER_MAX; ++i) {
        if (!to->members[i].used) {
            dst = &to->members[i];
            break;
        }
    }
    if (!dst) {
        pthread_mutex_unlock(&m->lock);
        return NSBC_NOSPC;
    }
    snprintf(to_c, sizeof(to_c), "%s", to->cfg.name);
    pthread_mutex_unlock(&m->lock);

    /* 先迁移媒体腿（引擎侧按 call_key 找到腿并改房间归属），成功后再改
     * 控制面成员表，避免"控制面已换房、媒体还在旧混音"的不一致。 */
    rc = conf_engine_move_leg(call_key, tenant_c, to_c);
    if (rc != NSBC_OK) {
        llog(LOG_WARN, "conf", "transfer ext=%s %s→%s 媒体迁移失败 rc=%d",
             ext_c, from_c, to_c, rc);
        return rc;
    }

    pthread_mutex_lock(&m->lock);
    mem = member_find_locked(m, call_key, &from);
    to = room_find_locked(m, tenant_c, to_c);
    dst = NULL;
    if (mem && to) {
        for (int i = 0; i < CONF_ROOM_MEMBER_MAX; ++i) {
            if (!to->members[i].used) {
                dst = &to->members[i];
                break;
            }
        }
    }
    if (!mem || !to || !dst) {
        pthread_mutex_unlock(&m->lock);
        (void)conf_engine_move_leg(call_key, tenant_c, from_c);
        return NSBC_NOENT;
    }
    *dst = *mem;
    snprintf(dst->room, sizeof(dst->room), "%s", to_c);
    snprintf(dst->tenant, sizeof(dst->tenant), "%s", tenant_c);
    memset(mem, 0, sizeof(*mem));
    --from->n_members;
    ++to->n_members;
    pthread_mutex_unlock(&m->lock);

    conf_event_emit("CONF_MEMBER_LEAVE", tenant_c, from_c, ext_c,
                    "\"reason\":\"transfer\"");
    conf_event_emit("CONF_MEMBER_JOIN", tenant_c, to_c, ext_c,
                    "\"reason\":\"transfer\"");
    llog(LOG_INFO, "conf", "transfer ext=%s %s→%s", ext_c, from_c, to_c);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */
/* 会议 SDP answer 裁剪（文档 §4.3）                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *p;
    size_t      len;
} conf_sdp_line_t;

static int conf_sdp_pt_in(const int *pts, int n, int pt)
{
    for (int i = 0; i < n; ++i) {
        if (pts[i] == pt)
            return 1;
    }
    return 0;
}

static int conf_sdp_enc_allowed(const char *enc, const char *allowed)
{
    char buf[128], *save = NULL, *tok;
    if (!enc || !enc[0] || !allowed || !allowed[0])
        return 0;
    snprintf(buf, sizeof(buf), "%s", allowed);
    for (tok = strtok_r(buf, ",", &save); tok;
         tok = strtok_r(NULL, ",", &save)) {
        size_t l = strlen(tok);
        if (l && strncasecmp(enc, tok, l) == 0)
            return 1;
    }
    return 0;
}

int conf_sdp_filter(const char *in, size_t inlen, const char *allowed_audio,
                    const char *allowed_video, char *out, size_t outsz)
{
    conf_sdp_line_t lines[192];
    int nl = 0, i, pos = 0;
    const char *p, *end;

    if (!in || !inlen || !out || outsz < 2)
        return NSBC_INVAL;
    p = in;
    end = in + inlen;
    while (p < end && nl < (int)(sizeof(lines) / sizeof(lines[0]))) {
        const char *e = (const char *)memchr(p, '\n', (size_t)(end - p));
        size_t len = e ? (size_t)(e - p) : (size_t)(end - p);
        if (len && p[len - 1] == '\r')
            --len;
        lines[nl].p = p;
        lines[nl].len = len;
        ++nl;
        p = e ? e + 1 : end;
    }

#define CONF_SDP_APPEND(pp, ln)                                              \
    do {                                                                     \
        if (pos + (int)(ln) + 2 > (int)outsz)                                \
            return NSBC_NOSPC;                                               \
        memcpy(out + pos, (pp), (ln));                                       \
        pos += (int)(ln);                                                    \
        out[pos++] = '\n';                                                   \
    } while (0)

    i = 0;
    /* 会话级行（第一个 m= 之前）原样保留 */
    while (i < nl &&
           !(lines[i].len >= 2 && lines[i].p[0] == 'm' && lines[i].p[1] == '=')) {
        CONF_SDP_APPEND(lines[i].p, lines[i].len);
        ++i;
    }

    while (i < nl) {
        int j = i + 1;
        char mline[256];
        char morig[256];
        char media[16] = "", proto[32] = "";
        int all_pts[32], nall = 0, keep[32], nkeep = 0;
        char encs[32][16];
        int have_enc[32];
        int field = 0, is_audio, is_video, k;
        char *save = NULL, *tok;
        size_t mlen = lines[i].len < sizeof(mline) - 1 ? lines[i].len
                                                       : sizeof(mline) - 1;

        while (j < nl &&
               !(lines[j].len >= 2 && lines[j].p[0] == 'm' &&
                 lines[j].p[1] == '='))
            ++j;

        memcpy(mline, lines[i].p, mlen);
        mline[mlen] = '\0';
        /* strtok_r 会就地写 '\0'，端口/协议要从未被破坏的副本取 */
        memcpy(morig, mline, mlen + 1);
        memset(have_enc, 0, sizeof(have_enc));
        memset(encs, 0, sizeof(encs));
        for (tok = strtok_r(mline, " \t", &save); tok;
             tok = strtok_r(NULL, " \t", &save), ++field) {
            if (field == 0) {
                const char *v = (tok[0] == 'm' && tok[1] == '=') ? tok + 2 : tok;
                snprintf(media, sizeof(media), "%s", v);
            } else if (field == 2) {
                snprintf(proto, sizeof(proto), "%s", tok);
            } else if (field >= 3 && nall < 32) {
                all_pts[nall++] = atoi(tok);
            }
        }
        /*  WebRTC offer：传输层带 DTLS（音视频 UDP/TLS/RTP/SAVPF，
         *  datachannel UDP/DTLS/SCTP）。answer 的 m= 段数/顺序必须与
         *  offer 完全一致（RFC 3264），少一段浏览器直接拒收整个 answer
         *  → 呼叫立即 BYE。所以 WebRTC 腿一律"保留段、只裁 PT"，
         *  绝不像传统 SIP 那样整段删除。 */
        const int webrtc = (strstr(proto, "UDP/TLS") != NULL) ||
                           (strstr(proto, "UDP/DTLS") != NULL);
        if (!media[0] || nall == 0) {
            if (webrtc && media[0]) {
                /* 无 PT 的段（如 m=application webrtc-datachannel）原样保留 */
                for (k = i; k < j; ++k)
                    CONF_SDP_APPEND(lines[k].p, lines[k].len);
            }
            i = j;  /* 没有 PT 的段直接丢弃 */
            continue;
        }

        /* 段内 rtpmap：PT → 编码名 */
        for (k = i + 1; k < j; ++k) {
            const conf_sdp_line_t *ln = &lines[k];
            if (ln->len > 10 && strncasecmp(ln->p, "a=rtpmap:", 9) == 0) {
                int pt = atoi(ln->p + 9);
                const char *sp = (const char *)memchr(ln->p + 9, ' ',
                                                      ln->len - 9);
                if (sp) {
                    const char *enc = sp + 1;
                    size_t el = ln->len - (size_t)(enc - ln->p);
                    const char *slash = (const char *)memchr(enc, '/', el);
                    if (slash)
                        el = (size_t)(slash - enc);
                    for (int q = 0; q < nall; ++q) {
                        if (all_pts[q] != pt || have_enc[q])
                            continue;
                        if (el >= sizeof(encs[q]))
                            el = sizeof(encs[q]) - 1;
                        memcpy(encs[q], enc, el);
                        encs[q][el] = '\0';
                        have_enc[q] = 1;
                        break;
                    }
                }
            }
        }

        is_audio = (strcmp(media, "audio") == 0);
        is_video = (strcmp(media, "video") == 0);
        if (webrtc && !is_audio && !is_video) {
            /* 其它 WebRTC 媒体段（application/datachannel 等）：会议引擎不处理，
             * 但必须原样回给浏览器以保持 answer 段数与 BUNDLE 一致性。
             * 不能用上面的 PT 重写路径——该类段的 fmt 不是数字 PT。 */
            for (k = i; k < j; ++k)
                CONF_SDP_APPEND(lines[k].p, lines[k].len);
            i = j;
            continue;
        }
        for (k = 0; k < nall; ++k) {
            const char *enc = have_enc[k] ? encs[k] : NULL;
            int ok = 0;
            if (is_audio && enc)
                ok = conf_sdp_enc_allowed(enc, allowed_audio);
            else if (is_video && enc && allowed_video && allowed_video[0])
                ok = conf_sdp_enc_allowed(enc, allowed_video);
            if (ok)
                keep[nkeep++] = all_pts[k];
        }
        if (nkeep == 0) {
            if (webrtc) {
                /* WebRTC：不能删段（否则 answer m= 数量不匹配 → 拒收）。
                 * 保留原 PT 列表让该段保持"启用"：SIP 侧照常工作，
                 * 引擎不处理的 codec/媒体类型由媒体层静默丢弃。 */
                for (k = 0; k < nall && nkeep < (int)(sizeof(keep) / sizeof(keep[0])); ++k)
                    keep[nkeep++] = all_pts[k];
            } else {
                i = j;  /* 该 m= 段没有引擎可处理的 codec：整段删除 */
                continue;
            }
        }

        /* 重写 m= 行的 PT 列表 */
        {
            char mout[256];
            int off = snprintf(mout, sizeof(mout), "m=%s %s",
                               media, proto);
            /* 端口：取原 m 行第二个字段（原样保留，含 0） */
            {
                char tmp[256];
                char *sv = NULL, *tk;
                int fd = 0;
                snprintf(tmp, sizeof(tmp), "%s", morig);
                for (tk = strtok_r(tmp, " \t", &sv); tk;
                     tk = strtok_r(NULL, " \t", &sv), ++fd) {
                    if (fd == 1) {
                        off = snprintf(mout, sizeof(mout), "m=%s %s %s",
                                       media, tk, proto);
                        break;
                    }
                }
            }
            for (k = 0; k < nkeep && off > 0 &&
                        off < (int)sizeof(mout) - 8; ++k)
                off += snprintf(mout + off, sizeof(mout) - (size_t)off,
                                " %d", keep[k]);
            if (off > 0) {
                size_t ol = strlen(mout);
                CONF_SDP_APPEND(mout, ol);
            }
        }
        /* 段内其余行：rtpmap/fmtp/rtcp-fb 按 PT 过滤，其它原样保留。
         * rtcp-fb 必须一起过滤：WebRTC offer 里每种 codec 都有
         * a=rtcp-fb:<pt> nack/pli，PT 被裁掉后残留的就是孤儿属性，
         * 浏览器 SDP 校验会当成非法字段拒收整个 answer。 */
        for (k = i + 1; k < j; ++k) {
            const conf_sdp_line_t *ln = &lines[k];
            int drop = 0;
            if (ln->len > 9 && strncasecmp(ln->p, "a=rtpmap:", 9) == 0)
                drop = !conf_sdp_pt_in(keep, nkeep, atoi(ln->p + 9));
            else if (ln->len > 8 && strncasecmp(ln->p, "a=fmtp:", 7) == 0)
                drop = !conf_sdp_pt_in(keep, nkeep, atoi(ln->p + 7));
            else if (ln->len > 10 && strncasecmp(ln->p, "a=rtcp-fb:", 10) == 0 &&
                     ln->p[10] >= '0' && ln->p[10] <= '9')
                drop = !conf_sdp_pt_in(keep, nkeep, atoi(ln->p + 10));
            if (!drop)
                CONF_SDP_APPEND(ln->p, ln->len);
        }
        i = j;
    }
#undef CONF_SDP_APPEND

    if (pos + 1 > (int)outsz)
        return NSBC_NOSPC;
    out[pos] = '\0';
    return pos;
}

int conf_show_all(conf_mgr_t *m, char *out, size_t outsz)
{
    conf_sbuf_t b = { out, outsz, 0 };
    /* 锁内只做摘要拷贝，锁外渲染：避免大批房间时媒体线程的状态回写
     * 在控制面锁上排队（文档 §7.4 的"不持锁渲染"要求）。 */
    typedef struct {
        char name[CONF_NAME_MAX];
        char tenant[32];
        int  members;
        int  max_members;
        int  locked;
        int  mix;
        char video[8];
    } conf_sum_t;
    conf_sum_t rows[CONF_ROOM_CAP];
    int n = 0;

    if (!m || !out || outsz == 0)
        return NSBC_INVAL;
    out[0] = '\0';
    pthread_mutex_lock(&m->lock);
    for (int i = 0; i < m->n_rooms && n < CONF_ROOM_CAP; ++i) {
        conf_room_slot_t *s = &m->rooms[i];
        if (!s->used)
            continue;
        snprintf(rows[n].name, sizeof(rows[n].name), "%s", s->cfg.name);
        snprintf(rows[n].tenant, sizeof(rows[n].tenant), "%s", s->cfg.tenant);
        rows[n].members = s->n_members;
        rows[n].max_members = s->cfg.max_members;
        rows[n].locked = s->cfg.locked;
        rows[n].mix = s->cfg.mix_mode;
        snprintf(rows[n].video, sizeof(rows[n].video), "%s",
                 s->cfg.video ? s->cfg.video_mode : "off");
        ++n;
    }
    pthread_mutex_unlock(&m->lock);

    sb_printf(&b, "%-16s %-10s %-9s %-8s %-12s %s\n",
              "room", "tenant", "members", "locked", "mix", "video");
    for (int i = 0; i < n; ++i) {
        char mem[16];
        snprintf(mem, sizeof(mem), "%d/%d", rows[i].members, rows[i].max_members);
        sb_printf(&b, "%-16s %-10s %-9s %-8d %-12s %s\n",
                  rows[i].name, rows[i].tenant, mem, rows[i].locked,
                  rows[i].mix ? "single-talker" : "all", rows[i].video);
    }
    if (n == 0)
        sb_printf(&b, "(no conference rooms configured)\n");
    return NSBC_OK;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
