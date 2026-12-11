#!/usr/bin/env bash
# 运行时行为对账闸：旧版 index.html  vs  ui2（同一容器、同一后端、同一登录态）
#
# 产出（默认 .local/parity/）：
#   fp-old/new.jsonl    可见能力指纹（标题/按钮/表头/标签/选项/占位符/链接/图标）
#   tbl-old/new.jsonl   表格数据指纹（列头 + 行签名集合）
#   form-old/new.jsonl  表单控件指纹（控件类型/取值/必填/范围）
#   stat-old/new.jsonl  统计区叶子文本（含数值，捕捉「取错字段名 ⇒ 渲染成 0/—」）
#   legacy-dict.json    旧版词典（用于等价归一：旧版硬编码英文 ≡ ui2 中文译文）
#
# 前置：Chrome 开 --remote-debugging-port=9334，且容器在 127.0.0.1:18443 上服务两版 UI。
# 用法: bash scripts/ui2-parity/run-all.sh [输出目录]
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$ROOT"
OUT="${1:-.local/parity}"
mkdir -p "$OUT"

R29="realtime channels cdrs metrics registrations security-center tenants extensions sip-profiles config gateways trunks routes dialplan-rules ai-backends time-groups queues queue-agents ivr-menus ha-groups billing rates balances transcode codecs webrtc ext/keys ext/webhooks ext/guide"
R17="cdrs channels tenants extensions sip-profiles gateways trunks route-groups time-groups queues ivr-menus ha-groups rates balances registrations codecs security-center"
R9="realtime metrics security-center billing transcode channels cdrs registrations codecs"

echo "=== 0) 生成旧版词典（等价归一依据）==="
node scripts/ui2-parity/build-legacy-dict.mjs web/static/js/lang-zh.js "$OUT/legacy-dict.json" || exit 1

run_dim () {   # $1=维度名  $2=probe 文件  $3=routes
  local dim="$1" probe="$2" routes="$3"
  echo "=== 采集 [$dim] ==="
  node scripts/ui2-parity/collect.mjs "scripts/ui2-parity/probes/$probe" "$routes" "$OUT/$dim-old.jsonl" old || return 1
  node scripts/ui2-parity/collect.mjs "scripts/ui2-parity/probes/$probe" "$routes" "$OUT/$dim-new.jsonl" new || return 1
}

run_dim fp   fingerprint.js "$R29"
run_dim tbl  table.js       "$R17"
run_dim form form.js        "$R29"
run_dim stat stat.js        "$R9"

echo
echo "################ 运行时能力差分 ################"
node scripts/ui2-parity/diff/fingerprint.mjs "$OUT/fp-old.jsonl" "$OUT/fp-new.jsonl" "$OUT/legacy-dict.json"
echo
node scripts/ui2-parity/diff/table.mjs "$OUT/tbl-old.jsonl" "$OUT/tbl-new.jsonl"
echo
node scripts/ui2-parity/diff/form.mjs "$OUT/form-old.jsonl" "$OUT/form-new.jsonl"
echo
node scripts/ui2-parity/diff/stat.mjs "$OUT/stat-old.jsonl" "$OUT/stat-new.jsonl"
