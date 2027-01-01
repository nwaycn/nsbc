/* =============================================================================
 * Phase 3+4: CDR WAL 兜底 — 文本文件健壮实现（batch + CRC + 文件头）
 *
 * Phase 3 骨架：纯文本追加 + 每次 flush + 无文件头 + 无校验 + replay 完不 truncate
 * Phase 4 升级：
 *   ✓ 文件头魔数 "NSBCWAL1" + 版本号 — 防止空/损坏文件被误 replay
 *   ✓ 每条记录带 CRC32 — replay 时跳过损坏记录（断电半写保护）
 *   ✓ batch append — 先攒内存队列（默认 64 条），满了/1s flush
 *   ✓ replay 完 truncate — 补写成功后清空文件（已落库不再需要）
 *   ✓ create 时自动补写文件头（若文件为空或不存在）
 *
 * Phase 5 升级路径：引入 sqlite3，WRITER 线程 + b2b_cdr_batch WAL 自动 flush
 *   PRAGMA journal_mode=WAL + synchronous=FULL
 *   CREATE TABLE cdr_events(id INTEGER PK AUTOINCREMENT, event_json TEXT, ts INTEGER, committed INTEGER DEFAULT 0)
 *
 * 为什么 Phase 4 还不用 sqlite3？
 *   sqlite3 是 ~2MB 单文件重依赖，牵涉 configure/Makefile/CI 全部改。
 *   当前文本 WAL 能做到断电安全（CRC 跳过损坏 + replay truncate），
 *   作为兜底层完全够用。BI/审计直连需求等真 sqlite3 再做。
 * ============================================================================= */

#include "cdr_wal.h"
#include "log.h"

#include <pthread.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>      /* snprintf — SQLite WAL SQL 构造 */
#include <time.h>
#include <unistd.h>   /* ftruncate / fileno — Linux/POSIX 需要 */

/* Phase E-04: SQLite WAL 后端（比文本 WAL 强：PRAGMA journal_mode=WAL + committed 字段 + SELECT replay）
 * configure pkg-config sqlite3 检测后写 -DNSBC_WITH_SQLITE 到 config.mk
 * 没检测到 sqlite3 时 #ifndef → 自动编译走文本 WAL 后端 */
#ifdef NSBC_WITH_SQLITE
#include <sqlite3.h>
#endif

/* ---- 文件头 ---- */
#define WAL_MAGIC    "NSBCWAL1"       /* 8 字节，无 \0 */
#define WAL_VERSION  2                /* 1=Phase 3 stub, 2=Phase 4 batch+CRC */
#define WAL_BATCH_MAX 64              /* 攒满 64 条触发 batch flush */

/* ---- CRC32（zlib 同款，标准多项式 0xEDB88320）---- */
static uint32_t crc32_table[256];
static int      crc32_table_ready = 0;

static void crc32_init_table(void)
{
    if (crc32_table_ready) return;
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc32_table[i] = c;
    }
    crc32_table_ready = 1;
}

static uint32_t crc32_buf(const uint8_t *data, size_t len)
{
    crc32_init_table();
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++)
        c = crc32_table[(c ^ data[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---- 记录格式 ----
 * 每条记录 = [CRC32(4B 大端) | 长度(4B 大端) | payload(NB) | \n(1B)]
 * payload 是 JSON 序列化的 cdr_event_t
 * CRC32 覆盖 长度 + payload（不覆盖 CRC 自己）
 * 这样 replay 时可以：
 *   1. 读 4+4=8 字节头 → 拿到 crc 和 len
 *   2. 读 payload(len 字节)
 *   3. 计算 payload 的 crc，对比记录里的 crc — 对得上才处理
 *   4. 任何一步读失败 → 跳过（断电半写保护）*/

/* ---- 内存 batch 队列 ---- */
typedef struct {
    char *lines[WAL_BATCH_MAX];
    size_t lens[WAL_BATCH_MAX];  /* 记录真实字节数：二进制含 NUL，不能用 strlen */
    int   count;
    int   dirty;                /* 有新数据没 flush */
    time_t last_flush_time;
} wal_batch_t;

struct cdr_wal {
    char      db_path[512];
    FILE     *fp;                /* 文本 WAL 后端 — #ifdef NSBC_WITH_SQLITE 时可能为 NULL */
    int       destroying;        /* destroy 已开始：阻止并发读接口再进入临界区 */
    pthread_mutex_t lock;
    wal_batch_t batch;           /* 文本 WAL 后端 batch 攒刷 */

#ifdef NSBC_WITH_SQLITE
    /* Phase E-04: SQLite WAL backend 额外字段 */
    sqlite3      *db;            /* sqlite3 连接，非 NULL 代表走 SQLite 后端；NULL 走文本 WAL */
    sqlite3_stmt *insert_stmt;   /* prepared INSERT — 热路径零 malloc，init 一次复用 */
#endif
};

static int wal_batch_flush_locked(cdr_wal_t *w);

/* Phase 6: 全局 WAL 指针（OAM show cdr_wal 命令访问）—— 原子读写，fini 先置 NULL 再销毁 */
static cdr_wal_t *g_wal_global = NULL;
void         cdr_wal_set_global(cdr_wal_t *w) { __atomic_store_n(&g_wal_global, w, __ATOMIC_RELEASE); }
cdr_wal_t   *cdr_wal_get_global(void)          { return __atomic_load_n(&g_wal_global, __ATOMIC_ACQUIRE); }

/* ------------------------------------------------------------------ */

/* 确保文件头存在。空文件或文件头不匹配 → 重建（写正确文件头）。
 * 已存在且匹配 → 不动，直接返回 OK。 */
static int wal_ensure_header(FILE *fp)
{
    if (!fp) return NSBC_ERR;

    rewind(fp);

    /* 检查当前文件头 */
    uint8_t head[8];
    size_t rd = fread(head, 1, sizeof(head), fp);
    if (rd == sizeof(head) && memcmp(head, WAL_MAGIC, 8) == 0) {
        /* 文件头正确，保留原有内容 */
        fseek(fp, 0, SEEK_END);
        return NSBC_OK;
    }

    /* 文件头不对或空文件 → 重建文件头 */
    if (ftruncate(fileno(fp), 0) != 0) {
        /* ftruncate 失败：试试 rewind + 写 */
        rewind(fp);
    } else {
        rewind(fp);
    }

    fwrite(WAL_MAGIC, 1, 8, fp);
    uint32_t ver = (uint32_t)WAL_VERSION;
    /* 大端序写入 version（4 字节） */
    uint8_t ver_bytes[4];
    ver_bytes[0] = (uint8_t)(ver >> 24);
    ver_bytes[1] = (uint8_t)(ver >> 16);
    ver_bytes[2] = (uint8_t)(ver >> 8);
    ver_bytes[3] = (uint8_t)(ver);
    fwrite(ver_bytes, 1, 4, fp);
    fflush(fp);

    rewind(fp);
    /* 追加到真实文件末尾（12 字节头之后的数据末尾） */
    fseek(fp, 0, SEEK_END);
    return NSBC_OK;
}

/* ------------------------------------------------------------------ */

int cdr_wal_create(const char *db_path, cdr_wal_t **out)
{
    if (!db_path || !out) return NSBC_INVAL;

    cdr_wal_t *w = (cdr_wal_t *)calloc(1, sizeof(*w));
    if (!w) return NSBC_NOMEM;

    strncpy(w->db_path, db_path, sizeof(w->db_path) - 1);
    pthread_mutex_init(&w->lock, NULL);
    w->batch.last_flush_time = time(NULL);

#ifdef NSBC_WITH_SQLITE
    /* Phase E-04: 优先 SQLite WAL 后端
     *
     * sqlite3_open_v2 + SQLITE_OPEN_FULLMUTEX 让 sqlite3 内部自己加锁，
     * 我们的 pthread_mutex 额外保护 billing 级别的批量调用。
     * PRAGMA journal_mode=WAL — SQLite 自身 WAL（不是我们的文本 WAL！）
     * PRAGMA synchronous=FULL — 每次提交 fsync，掉电/进程被杀后事务不丢
     * PRAGMA journal_size_limit=32MB — 防止 WAL 膨胀
     * CREATE TABLE IF NOT EXISTS — re-open 不重复创建 */
    {
        char *sql_err = NULL;
        int rc = sqlite3_open_v2(db_path, &w->db,
            SQLITE_OPEN_CREATE | SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, NULL);
        if (rc == SQLITE_OK && w->db) {
            /* 一组 PRAGMA（必须在事务外执行，直接 sqlite3_exec 即可）*/
            if (sqlite3_exec(w->db,
                "PRAGMA journal_mode=WAL;"
                "PRAGMA synchronous=FULL;"
                "PRAGMA busy_timeout=5000;"
                "PRAGMA journal_size_limit=32000000;"
                "CREATE TABLE IF NOT EXISTS cdr_events ("
                "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "  event_json TEXT NOT NULL,"
                "  committed INTEGER DEFAULT 0,"
                "  ts INTEGER NOT NULL"
                ");",
                NULL, NULL, &sql_err) == SQLITE_OK) {

                /* 预编译 INSERT — 热路径零 malloc，prepare 一次复用 */
                const char *ins_sql =
                    "INSERT INTO cdr_events(event_json, committed, ts) VALUES(?, 0, ?);";
                if (sqlite3_prepare_v2(w->db, ins_sql, -1, &w->insert_stmt, NULL) == SQLITE_OK) {
                    log_info("cdr_wal", "Phase E-04: sqlite3 WAL backend ok (db=%s)", db_path);
                    *out = w;
                    return NSBC_OK;
                }
            } else {
                log_warn("cdr_wal", "Phase E-04: sqlite3 PRAGMA failed: %s",
                         sql_err ? sql_err : "unknown");
                if (sql_err) sqlite3_free(sql_err);
            }
            /* sqlite3 后端初始化失败 → 清理，fallback 文本 WAL */
            if (w->insert_stmt) { sqlite3_finalize(w->insert_stmt); w->insert_stmt = NULL; }
            sqlite3_close(w->db);
            w->db = NULL;
            log_warn("cdr_wal", "Phase E-04: sqlite3 backend failed, falling back to text WAL");
        } else {
            log_warn("cdr_wal", "Phase E-04: sqlite3_open_v2 rc=%d, falling back to text WAL", rc);
            w->db = NULL;
        }
    }
#endif /* NSBC_WITH_SQLITE */

    /* ---- Fallback: 文本 WAL 后端（Phase 4 CRC+batch） ----
     * 只有 #ifndef NSBC_WITH_SQLITE 或 sqlite3 初始化失败时才走到这里。
     * 代码块：读写追加模式 + wal_ensure_header（与 Phase 4 完全一致）*/
    w->fp = fopen(db_path, "a+");
    if (!w->fp) {
        pthread_mutex_destroy(&w->lock);
        free(w);
        return NSBC_ERR;
    }

    pthread_mutex_lock(&w->lock);
    int rc = wal_ensure_header(w->fp);
    pthread_mutex_unlock(&w->lock);

    if (rc != NSBC_OK) {
        fclose(w->fp);
        w->fp = NULL;
        pthread_mutex_destroy(&w->lock);
        free(w);
        return rc;
    }

    *out = w;
    return NSBC_OK;
}

void cdr_wal_destroy(cdr_wal_t *w)
{
    if (!w) return;

    pthread_mutex_lock(&w->lock);
    w->destroying = 1;

#ifdef NSBC_WITH_SQLITE
    if (w->db) {
        /* Phase E-04: SQLite WAL — checkpoint WAL 把 committed 刷回主文件 + 关闭 */
        if (w->insert_stmt) { sqlite3_finalize(w->insert_stmt); w->insert_stmt = NULL; }
        char *chkpt_err = NULL;
        sqlite3_exec(w->db, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, &chkpt_err);
        if (chkpt_err) sqlite3_free(chkpt_err);
        sqlite3_close(w->db);
        w->db = NULL;
        /* 句柄空壳保留不 free：obs_control show cdr_wal 在 get_global 与 uncommitted_count
         * 之间无锁持有旧 w，保留空壳（destroying=1 + 有效 mutex）避免 UAF；仅 ~700B。 */
        pthread_mutex_unlock(&w->lock);
        return;
    }
#endif

    /* 文本 WAL 后端：析构前真正把 batch 残留写入文件并落盘（原来只 free 不写 → 静默丢批次） */
    if (w->batch.count > 0 && w->fp) {
        (void)wal_batch_flush_locked(w);
    }
    /* 释放所有残留内存与文件句柄（幂等），保留空壳 struct + lock 防无锁读者 UAF */
    for (int i = 0; i < WAL_BATCH_MAX; i++) {
        if (w->batch.lines[i]) {
            free(w->batch.lines[i]);
            w->batch.lines[i] = NULL;
        }
    }
    w->batch.count = 0;
    w->batch.dirty = 0;
    FILE *fp = w->fp;
    w->fp = NULL;
    if (fp) {
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
    }
    pthread_mutex_unlock(&w->lock);
}

/* ------------------------------------------------------------------ */

/* 序列化一条完整话单为 JSON（malloc，调用方 free）。
 * 关键：必须与 Web / poller 看到的字段完全一致（cdr_event_to_json），
 * 否则崩溃恢复后的话单会缺 codec / IP / 时间戳等列。
 * 旧实现只序列化 6 个字段，replay 时话单不完整。 */
static char *serialize_event_alloc(const cdr_event_t *ev)
{
    return cdr_event_to_json(ev);
}

/* 把一条完整记录序列化为带 CRC32 的二进制格式
 * 最终格式：[CRC32(4B 大端) | LEN(4B 大端) | payload(NB) | \n(1B)]
 * CRC32 覆盖 LEN + payload（不含 CRC 自己 + \n）
 *
 * 直接顺序写：省掉原 tmp buffer 自覆盖的额外一次 memcpy。
 * 步骤：先写 LEN + payload → 算 CRC → 把 CRC 写最前 → 追加 \n */
static int pack_record(const char *payload, char *buf, size_t buflen)
{
    size_t plen = strlen(payload);
    size_t need = 4 + 4 + plen + 1; /* crc(4) + len(4) + payload + \n */
    if (need > buflen) return -1;

    /* 先写 LEN(4) + PAYLOAD(N) 到 buf+4，这样 CRC 可以直接对 [buf+4, buf+4+plen) 算 */
    uint32_t len_be = (uint32_t)plen;
    buf[4]  = (char)(len_be >> 24); buf[5] = (char)(len_be >> 16);
    buf[6]  = (char)(len_be >> 8);  buf[7] = (char)(len_be);
    memcpy(buf + 8, payload, plen);

    /* 对 [LEN + PAYLOAD] 段算 CRC32 */
    uint32_t crc = crc32_buf((const uint8_t *)buf + 4, 4 + plen);

    /* CRC(4) 写 buf[0..3] */
    buf[0] = (char)(crc >> 24); buf[1] = (char)(crc >> 16);
    buf[2] = (char)(crc >> 8);  buf[3] = (char)(crc);

    /* 末尾 \n */
    buf[8 + plen] = '\n';

    return (int)need;
}

/* batch flush — 锁内调用；只有完整写入 + fsync 成功才清空内存批，失败保留待重试 */
static int wal_batch_flush_locked(cdr_wal_t *w)
{
    if (!w || !w->fp || w->batch.count == 0) return NSBC_OK;
    if (w->batch.count > WAL_BATCH_MAX) return NSBC_ERR;

    /* 拼一个大 buffer 批量写，比多次 fwrite 快 */
    size_t total = 0;
    for (int i = 0; i < w->batch.count; i++) {
        if (!w->batch.lines[i] || w->batch.lens[i] == 0) return NSBC_ERR;
        total += w->batch.lens[i];
    }

    char *bigbuf = (char *)malloc(total);
    if (!bigbuf) return NSBC_NOMEM;   /* 内存不足不清批，下次重试 */

    size_t offset = 0;
    for (int i = 0; i < w->batch.count; i++) {
        size_t n = w->batch.lens[i];
        memcpy(bigbuf + offset, w->batch.lines[i], n);
        offset += n;
    }

    clearerr(w->fp);
    fseek(w->fp, 0, SEEK_END);
    size_t wr = fwrite(bigbuf, 1, offset, w->fp);
    free(bigbuf);

    if (wr != offset || fflush(w->fp) != 0 || fsync(fileno(w->fp)) != 0) {
        clearerr(w->fp);
        /* 保留内存批（部分已写盘的重写可能产生重复，由下游唯一键幂等去重，绝不丢单） */
        return NSBC_ERR;
    }

    for (int i = 0; i < w->batch.count; i++) {
        free(w->batch.lines[i]);
        w->batch.lines[i] = NULL;
    }
    w->batch.count = 0;
    w->batch.dirty = 0;
    w->batch.last_flush_time = time(NULL);
    return NSBC_OK;
}

int cdr_wal_append(cdr_wal_t *w, const cdr_event_t *ev)
{
    if (!w || !ev) return NSBC_INVAL;

    /* 序列化到堆：完整话单 JSON 可能超过 1KB（含录音路径/IP/codec）*/
    char *json = serialize_event_alloc(ev);
    if (!json) return NSBC_ERR;

    pthread_mutex_lock(&w->lock);
    if (w->destroying) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_ERR;
    }

#ifdef NSBC_WITH_SQLITE
    if (w->db && w->insert_stmt) {
        /* Phase E-04: SQLite WAL backend — 预编译 stmt，热路径零 malloc
         *
         * sqlite3_bind_text + SQLITE_TRANSIENT — sqlite3 内部 memcpy 到自己的 buffer
         * sqlite3_step 执行 INSERT（PRAGMA journal_mode=WAL → sqlite3 自身 WAL 保证原子性）
         * sqlite3_reset + sqlite3_clear_bindings — 复用 stmt，避免每次 prepare
         *
         * synchronous=FULL — 每次提交 fsync，掉电/进程被杀后事务不丢
         * busy_timeout=5000 — 磁盘 WAL checkpoint 时可能临时阻塞，等 5s 够了 */
        sqlite3_bind_text(w->insert_stmt, 1, json, -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(w->insert_stmt, 2, (sqlite3_int64)nsbc_now_ms());
        int rc = sqlite3_step(w->insert_stmt);
        sqlite3_reset(w->insert_stmt);
        sqlite3_clear_bindings(w->insert_stmt);

        if (rc == SQLITE_DONE) {
            pthread_mutex_unlock(&w->lock);
            free(json);
            return NSBC_OK;
        }
        /* SQLite 写失败 — 日志后 return NSBC_ERR 让 billing persist_batch 降级 spool */
        log_warn("cdr_wal", "Phase E-04: sqlite3_step rc=%d (%s)",
                 rc, sqlite3_errmsg(w->db));
        pthread_mutex_unlock(&w->lock);
        free(json);
        return NSBC_ERR;
    }
#endif

    /* 文本 WAL fallback（Phase 4 CRC+batch）*/
    /* 打包成带 CRC 的二进制格式（完整 JSON 可达数 KB，缓冲区留足）*/
    char packed[8192];
    int pn = pack_record(json, packed, sizeof(packed));
    if (pn < 0 || pn >= (int)sizeof(packed)) {
        pthread_mutex_unlock(&w->lock);
        free(json);
        return NSBC_ERR;
    }
    free(json);

    /* 放进 batch：满批先落盘，若落盘失败必须返回错误，严禁越界写 lines[64] */
    if (w->batch.count >= WAL_BATCH_MAX) {
        if (wal_batch_flush_locked(w) != NSBC_OK) {
            pthread_mutex_unlock(&w->lock);
            return NSBC_ERR;
        }
    }
    /* 二进制记录含 NUL 字节，必须按长度保存，不能 strdup */
    w->batch.lines[w->batch.count] = (char *)malloc((size_t)pn);
    if (!w->batch.lines[w->batch.count]) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_NOMEM;
    }
    memcpy(w->batch.lines[w->batch.count], packed, (size_t)pn);
    w->batch.lens[w->batch.count] = (size_t)pn;
    w->batch.count++;
    w->batch.dirty = 1;

    /* 只在攒满一批时落盘；调用方（billing_persist_batch）在一批末尾显式调
     * cdr_wal_flush()，把 n 条话单合并成一次 fsync —— 原来这里无条件 flush，
     * 等于把 WAL_BATCH_MAX 批处理完全关掉：每个 CDR 一次 fflush+fsync
     * （机械盘 5~10ms/条），高话务下 flush worker 直接被打满、ring 溢出丢话单。*/
    if (w->batch.count >= WAL_BATCH_MAX) {
        if (wal_batch_flush_locked(w) != NSBC_OK) {
            pthread_mutex_unlock(&w->lock);
            return NSBC_ERR;
        }
    }

    pthread_mutex_unlock(&w->lock);
    return NSBC_OK;
}

/* 显式落盘（一批 CDR append 完调一次）。SQLite 后端每条 INSERT 已提交，
 * 这里 count==0 直接返回 OK。*/
int cdr_wal_flush(cdr_wal_t *w)
{
    int rc;
    if (!w) return NSBC_INVAL;
    pthread_mutex_lock(&w->lock);
    if (w->destroying) {
        pthread_mutex_unlock(&w->lock);
        return NSBC_ERR;
    }
    rc = wal_batch_flush_locked(w);
    pthread_mutex_unlock(&w->lock);
    return rc;
}

/* ------------------------------------------------------------------ */

/* Phase 4: 真 replay — CRC 校验 + 跳过损坏 + 补写 truncate
 *
 * 读取格式：[CRC32(4)][LEN(4)][PAYLOAD(LEN)][\n]
 * 每循环：
 *   1. 读 CRC + LEN = 8 字节
 *   2. 读 LEN 字节 payload
 *   3. 计算 payload 的 CRC，对比 — 不匹配 → 跳过损坏记录 + 继续
 *   4. 匹配 → 视为合法事件（Phase 5 补 json parse → dbal_cdr_batch）
 *
 * 本函数 Phase 4 只负责：识别合法事件 + 返回 replay 条数 + truncate 文件
 * 真正的 DBAL 补写在 Phase 5 sqlite3 引入后加 */
int cdr_wal_replay_ex(cdr_wal_t *w, cdr_wal_replay_cb cb, void *ud, int max_events)
{
    if (!w) return 0;

#ifdef NSBC_WITH_SQLITE
    if (w->db) {
        pthread_mutex_lock(&w->lock);
        if (w->destroying) {
            pthread_mutex_unlock(&w->lock);
            return 0;
        }

        /* 取未提交事件：有上限时只处理最新 max_events 条（崩溃窗口内最可能
         * 未投递的就是尾部），否则按 id 升序全量处理。
         * 关键：必须真正调用 cb 重新投递，交付成功才 committed=1。
         * 旧实现只计数然后直接 UPDATE committed=1 —— 等于把话单悄悄丢掉。 */
        const char *sel_sql = (max_events > 0)
            ? "SELECT id, event_json FROM cdr_events WHERE committed=0 ORDER BY id DESC LIMIT ?;"
            : "SELECT id, event_json FROM cdr_events WHERE committed=0 ORDER BY id ASC;";
        sqlite3_stmt *sel = NULL;
        if (sqlite3_prepare_v2(w->db, sel_sql, -1, &sel, NULL) != SQLITE_OK) {
            pthread_mutex_unlock(&w->lock);
            return 0;
        }
        if (max_events > 0)
            sqlite3_bind_int(sel, 1, max_events);

        sqlite3_stmt *upd = NULL;
        if (sqlite3_prepare_v2(w->db,
                "UPDATE cdr_events SET committed=1 WHERE id=?;", -1, &upd, NULL) != SQLITE_OK) {
            sqlite3_finalize(sel);
            pthread_mutex_unlock(&w->lock);
            return 0;
        }

        int ok = 0;
        int failed = 0;
        while (sqlite3_step(sel) == SQLITE_ROW) {
            sqlite3_int64 id = sqlite3_column_int64(sel, 0);
            const char *json = (const char *)sqlite3_column_text(sel, 1);
            int rc = 0;
            if (!json) rc = -1;
            else if (cb) rc = cb(ud, json, strlen(json));
            if (rc != 0) { failed = 1; break; }
            sqlite3_bind_int64(upd, 1, id);
            sqlite3_step(upd);
            sqlite3_reset(upd);
            sqlite3_clear_bindings(upd);
            ok++;
        }
        sqlite3_finalize(upd);
        sqlite3_finalize(sel);

        /* 全部交付成功 → 只删除已 committed 的行；未处理到的旧行保留，
         * 下次启动继续按"最新优先"重投递，绝不把未交付话单直接删掉。 */
        if (!failed) {
            sqlite3_exec(w->db, "DELETE FROM cdr_events WHERE committed=1;", NULL, NULL, NULL);
            sqlite3_exec(w->db, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, NULL);
        } else {
            sqlite3_exec(w->db, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, NULL);
            log_warn("cdr_wal", "replay: delivery failed after %d events — WAL retained", ok);
        }

        if (ok > 0)
            log_info("cdr_wal", "replay: %d events re-delivered%s", ok,
                     failed ? " (partial)" : " → WAL cleared");

        pthread_mutex_unlock(&w->lock);
        return ok;
    }
#endif

    /* ---- Fallback: 文本 WAL replay（CRC 校验 + 真重投递）---- */
    if (!w->fp) return 0;

    pthread_mutex_lock(&w->lock);
    if (w->destroying) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }

    /* 先 flush batch 里残留的；失败则不继续 replay/truncate，避免混淆数据 */
    if (wal_batch_flush_locked(w) != NSBC_OK) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }

    /* 回到文件头，跳过 12 字节文件头 */
    rewind(w->fp);
    uint8_t head[12];
    if (fread(head, 1, 12, w->fp) != 12 || memcmp(head, WAL_MAGIC, 8) != 0) {
        /* 文件头损坏，直接 truncate 重建 */
        log_warn("cdr_wal", "replay: file header corrupted, truncating");
        ftruncate(fileno(w->fp), 0);
        wal_ensure_header(w->fp);
        pthread_mutex_unlock(&w->lock);
        return 0;
    }

    /* Pass 1：统计合法记录数（遇到损坏半写即止）*/
    int total = 0;
    while (1) {
        uint8_t crc_buf[4], len_buf[4];
        if (fread(crc_buf, 1, 4, w->fp) < 4) break;
        if (fread(len_buf, 1, 4, w->fp) < 4) break;
        uint32_t plen = ((uint32_t)len_buf[0] << 24) | ((uint32_t)len_buf[1] << 16)
                      | ((uint32_t)len_buf[2] << 8)  |  (uint32_t)len_buf[3];
        if (plen == 0 || plen > 8192) break;
        char payload[8193];
        if (fread(payload, 1, plen, w->fp) != plen) break;
        if (fgetc(w->fp) != '\n') break;
        uint8_t *check = (uint8_t *)malloc(4 + plen);
        if (!check) break;
        memcpy(check, len_buf, 4);
        memcpy(check + 4, payload, plen);
        uint32_t calc = crc32_buf(check, 4 + plen);
        free(check);
        uint32_t rec = ((uint32_t)crc_buf[0] << 24) | ((uint32_t)crc_buf[1] << 16)
                     | ((uint32_t)crc_buf[2] << 8)  |  (uint32_t)crc_buf[3];
        if (calc != rec) break;
        total++;
    }

    /* 有上限时只重投最新 max_events 条（旧记录视为早已交付）*/
    int skip = (max_events > 0 && total > max_events) ? total - max_events : 0;

    /* Pass 2：跳过最旧 skip 条，逐条真正交付；keep_end 记录"已交付区"起点，
     * 成功后只截掉已交付的尾部，未交付的旧记录保留，等下次启动继续投。*/
    fseek(w->fp, 12, SEEK_SET);
    int idx = 0, ok = 0, failed = 0;
    long keep_end = 12;
    while (idx < total) {
        uint8_t crc_buf[4], len_buf[4];
        if (fread(crc_buf, 1, 4, w->fp) < 4) { failed = 1; break; }
        if (fread(len_buf, 1, 4, w->fp) < 4) { failed = 1; break; }
        uint32_t plen = ((uint32_t)len_buf[0] << 24) | ((uint32_t)len_buf[1] << 16)
                      | ((uint32_t)len_buf[2] << 8)  |  (uint32_t)len_buf[3];
        if (plen == 0 || plen > 8192) { failed = 1; break; }
        char payload[8193];
        if (fread(payload, 1, plen, w->fp) != plen) { failed = 1; break; }
        if (fgetc(w->fp) != '\n') { failed = 1; break; }
        payload[plen] = '\0';
        idx++;
        if (idx <= skip) {
            keep_end = ftell(w->fp);   /* 未交付的旧记录：保留 */
            continue;
        }
        int rc = 0;
        if (cb) rc = cb(ud, payload, plen);
        if (rc != 0) { failed = 1; break; }
        ok++;
    }

    if (!failed) {
        /* 只截掉已交付的尾部，保留 [12, keep_end) 未交付旧记录 */
        fflush(w->fp);
        if (ftruncate(fileno(w->fp), keep_end) != 0) {
            ftruncate(fileno(w->fp), 0);
            wal_ensure_header(w->fp);
        }
        fseek(w->fp, 0, SEEK_END);
        log_info("cdr_wal", "replay: %d events re-delivered (kept=%d old) → tail truncated",
                 ok, skip);
    } else {
        log_warn("cdr_wal", "replay: delivery failed after %d events — WAL retained", ok);
    }

    pthread_mutex_unlock(&w->lock);
    return ok;
}

int cdr_wal_replay(cdr_wal_t *w)
{
    return cdr_wal_replay_ex(w, NULL, NULL, 0);
}

void cdr_wal_clear(cdr_wal_t *w)
{
    if (!w) return;
    pthread_mutex_lock(&w->lock);
    if (w->destroying) {
        pthread_mutex_unlock(&w->lock);
        return;
    }
#ifdef NSBC_WITH_SQLITE
    if (w->db) {
        sqlite3_exec(w->db, "DELETE FROM cdr_events;", NULL, NULL, NULL);
        sqlite3_exec(w->db, "PRAGMA wal_checkpoint(TRUNCATE);", NULL, NULL, NULL);
        pthread_mutex_unlock(&w->lock);
        return;
    }
#endif
    if (w->fp) {
        fflush(w->fp);
        for (int i = 0; i < WAL_BATCH_MAX; i++) {
            if (w->batch.lines[i]) {
                free(w->batch.lines[i]);
                w->batch.lines[i] = NULL;
            }
        }
        w->batch.count = 0;
        w->batch.dirty = 0;
        ftruncate(fileno(w->fp), 0);
        wal_ensure_header(w->fp);
        fflush(w->fp);
    }
    pthread_mutex_unlock(&w->lock);
}

/* ------------------------------------------------------------------ */

int cdr_wal_uncommitted_count(cdr_wal_t *w)
{
    if (!w) return 0;

    pthread_mutex_lock(&w->lock);
    if (w->destroying) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }
#ifdef NSBC_WITH_SQLITE
    if (w->db) {
        /* Phase E-04: SQLite WAL — committed=0 就是未补写事件数 */
        sqlite3_stmt *sel = NULL;
        if (sqlite3_prepare_v2(w->db,
            "SELECT COUNT(*) FROM cdr_events WHERE committed=0;", -1, &sel, NULL) != SQLITE_OK) {
            pthread_mutex_unlock(&w->lock);
            return 0;
        }
        int count = 0;
        if (sqlite3_step(sel) == SQLITE_ROW) count = sqlite3_column_int(sel, 0);
        sqlite3_finalize(sel);
        pthread_mutex_unlock(&w->lock);
        return count;
    }
#endif

    /* 文本 WAL fallback — 统计文件头后记录数 */
    if (!w->fp) {
        pthread_mutex_unlock(&w->lock);
        return 0;
    }

    rewind(w->fp);
    /* 跳过文件头 12 字节 */
    uint8_t skip[12];
    if (fread(skip, 1, 12, w->fp) < 12) {
        pthread_mutex_unlock(&w->lock);
        return 0;  /* 空文件 */
    }

    int count = 0;
    while (1) {
        uint8_t crc_buf[4], len_buf[4];
        if (fread(crc_buf, 1, 4, w->fp) < 4) break;
        if (fread(len_buf, 1, 4, w->fp) < 4) break;

        uint32_t plen = ((uint32_t)len_buf[0] << 24) | ((uint32_t)len_buf[1] << 16)
                       | ((uint32_t)len_buf[2] << 8)  |  (uint32_t)len_buf[3];
        if (plen == 0 || plen > 8192) break;

        if (fseek(w->fp, (long)plen + 1, SEEK_CUR) != 0) break;  /* skip payload + \n */
        count++;
    }

    pthread_mutex_unlock(&w->lock);
    return count;
}

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
