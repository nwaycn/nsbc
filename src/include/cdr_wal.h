#ifndef NSBC_CDR_WAL_H
#define NSBC_CDR_WAL_H

/* =============================================================================
 * Phase 3+4: CDR WAL 兜底 — 文本文件健壮实现（batch + CRC + 文件头）
 *
 * Phase 3 骨架：纯文本追加 stub（无文件头、无校验、每次 flush）
 * Phase 4 升级（已落地）：
 *   ✓ 文件头 "NSBCWAL1" + version 2 — 防止空/损坏文件被误 replay
 *   ✓ 每条记录带 CRC32 — replay 时跳过损坏记录（断电半写保护）
 *   ✓ batch append 结构（WAL_BATCH_MAX=64）— 代码结构预留，当前保守每条 flush
 *   ✓ replay 完 truncate — 已补写成功后清空 WAL 文件
 *   ✓ 记录格式：[CRC32(4)][LEN(4, 大端)][PAYLOAD(LEN)][\n]
 *   ✓ 纯文本 JSON payload（可读性好，tail -f 能直接看）
 *
 * Phase 5 升级路径：引入 sqlite3
 *   PRAGMA journal_mode=WAL + synchronous=FULL（每次提交 fsync，掉电不丢）
 *   CREATE TABLE cdr_events(id INTEGER PK AUTOINCREMENT, event_json TEXT, ts INTEGER, committed INTEGER DEFAULT 0)
 *   cdr_wal_append → INSERT + PRAGMA wal_checkpoint(PASSIVE)
 *   cdr_wal_replay → SELECT WHERE committed=0 → dbal_cdr_batch → UPDATE committed=1
 *   billing.c 接线：persist_batch 失败 → cdr_wal_append → 再失败 → spool.bin
 *
 * OAM 命令预留：`show cdr_wal` → cdr_wal_uncommitted_count + 最近 N 条原文
 * ============================================================================= */

#include "nsbc_common.h"
#include "cdr.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cdr_wal cdr_wal_t;

/* 创建/销毁
 * db_path: Phase 3 stub 下是纯文本文件路径（每行一条 JSON）；
 *          Phase 4 替换成真 SQLite 文件路径。 */
int  cdr_wal_create(const char *db_path, cdr_wal_t **out);
void cdr_wal_destroy(cdr_wal_t *w);

/* 写入（billing persist_batch 失败时调）
 * 返回 NSBC_OK   = 写入成功（进 WAL）
 *        NSBC_ERR = 都失败（spool.bin 再兜）
 * 注意：append 只进内存批，攒满 WAL_BATCH_MAX 或调用 cdr_wal_flush() 才落盘。*/
int  cdr_wal_append(cdr_wal_t *w, const cdr_event_t *ev);

/* 显式落盘：把内存批合并成一次 write + fflush + fsync。
 * 调用方应在"一批 CDR 全部 append 完"后调一次（如 billing_persist_batch 末尾），
 * 这样 N 条话单只付一次同步 IO，而不是每条一次。 */
int  cdr_wal_flush(cdr_wal_t *w);

/* replay 回调：ud 由调用方持有；json/len 是一条完整话单的 JSON。
 * 返回 0=已成功交付（可标记 committed / truncate）；非 0=交付失败，
 * replay 停止并保留剩余记录，等下次启动重试。 */
typedef int (*cdr_wal_replay_cb)(void *ud, const char *json, size_t len);

/* 启动时 replay：从 WAL 读未提交事件，逐条交给 cb 重新投递。
 * max_events<=0 表示不限制（文本后端会做尾部截断以适配 ring）。
 * 返回成功交付条数；<0 错误。cb 为 NULL 时退化为"仅清空"（旧行为）。
 * 只有全部交付成功后才清空 WAL；任一失败则保留，不丢话单。 */
int  cdr_wal_replay_ex(cdr_wal_t *w, cdr_wal_replay_cb cb, void *ud, int max_events);

/* 兼容旧调用：等价于 replay_ex(w, NULL, NULL, 0)（只清空不重投）。*/
int  cdr_wal_replay(cdr_wal_t *w);

/* 清空 WAL（已确认交付后调用；文本后端重建文件头，SQLite 删除全部行）。*/
void cdr_wal_clear(cdr_wal_t *w);

/* 查询 WAL 里未提交事件数（OAM `show cdr_wal` 用）*/
int  cdr_wal_uncommitted_count(cdr_wal_t *w);

/* Phase 6: 全局 WAL 指针存取（OAM show cdr_wal 命令）*/
void         cdr_wal_set_global(cdr_wal_t *w);
cdr_wal_t   *cdr_wal_get_global(void);

#ifdef __cplusplus
}
#endif

#endif /* NSBC_CDR_WAL_H */

/*
    Author:       李浩 (Li Hao)
    Company:      上海宁卫信息技术有限公司 (Shanghai Nway Co., Ltd.)
    Email:        1354608370@qq.com
    Licensed:     Apache License 2.0
    Copyright:    2024-2026
*/
