# NSBC 当前状态（2026-12-09）

> 机器可读的进度快照；详细背景与验收步骤见 `handoff.md` 同名章节。

## 最近提交

- `1a1a73d` Address review findings for CANCEL, PRACK and non-2xx ACK
  - `src/sip/b2bua.c`
  - `src/include/b2bua.h`
- `c2eefce` Fix SIP CANCEL branch, 100rel PRACK and non-2xx ACK
  - `src/sip/b2bua.c`、`src/sip/sip_build.c`、`src/sip/sip_txn.c`
  - `src/include/sip_txn.h`、`src/include/b2bua.h`

## 已完成

- CANCEL 与对应 INVITE 复用同一 top Via branch / CSeq number（初始 INVITE、本地
  re-INVITE、对端转发的 re-INVITE）；re-INVITE CANCEL 带 To tag。
- 100rel 按 profile `enable_prack`（含 dialplan force 三态）声明：
  - 未开启：INVITE 不声明 100rel，B 腿可靠 1xx 降级透传；
  - 开启：对 B 腿 `Require:100rel` 的 1xx 由 NSBC 自行发 PRACK；
    仅在 A 声明 `Supported`/`Require: 100rel` 时向 A 转发可靠 1xx；
    A 的 PRACK 一律本地收口（pending/last-acked 回 200，其余 481），不转发。
- 非 2xx 终响应必 ACK：486/487（同 INVITE branch/CSeq）、401/407/302（重试前）、
  2xx 超大 SDP 改走对话 ACK。
- CANCEL 后旧 INVITE 客户端事务转入 `cancel_wait_inv`，终响应/Timer B 收口后再
  销毁呼叫；ACK 用 CANCEL 时快照（`cancel_snap_*`）构造，不污染队列重派的新腿。
- NSBC 自己的 PRACK 使用独立事务槽 `prack_txn`；RSeq 跨 PRACK 严格 +1。

## 未验证

- 本机未编译、未运行单测（按约定）。
- 未部署远端 10.0.0.80。

## 待办

1. 远端构建（nsbcd）并抓包验收：CANCEL branch 一致、可靠 1xx 后 PRACK、
   486/487 后 ACK、无重复 180/486。
2. 回归：`enable_prack=false`、hold/unhold、REFER 转接、BYE 路径、队列重派。
3. 验证通过后更新本文件与 `handoff.md` 的“未验证”状态。
