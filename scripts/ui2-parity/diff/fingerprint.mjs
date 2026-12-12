#!/usr/bin/env node
// 运行时能力差分：比对两版 UI 在同一后端、同一路由下真实渲染出来的可见能力指纹。
// 补的是源码静态对账的盲区（渲染条件、实际文案、图标是否真渲染出来）。
import fs from 'node:fs';

// ===== 旧版词典（lang-zh.js）作为「等价归一」的依据 =====
// 旧版有些文案是**硬编码英文**（没走 t()），但旧词典里其实有对应中文；
// ui2 走了 t() ⇒ 渲染成中文 ⇒ 纯文本比对会把它们判成「旧版有 ui2 无」。
// 规则：若 ui2 的文本 Y 恰好等于旧词典里 X 的译文，则 X ≡ Y（能力等价，不算差异）。
const DICT_PATH = process.argv[4] || '.local/legacy-dict.json';
let legacyDict = {};
if (fs.existsSync(DICT_PATH)) {
  try { legacyDict = JSON.parse(fs.readFileSync(DICT_PATH, 'utf8')); } catch (e) { legacyDict = {}; }
}
// 已知等价对：两版互切入口是有意为之（旧版顶栏有「新版 UI」、ui2 用户菜单有「旧版 UI」），
// 不是「旧版有 ui2 无」的能力缺口 —— 不加白名单的话每个路由都会报一条噪声。
const EQUIV_PAIRS = [
  ["新版 UI", "旧版 UI"],
];
const whitelisted = (x, y) => EQUIV_PAIRS.some(([a, b]) => (x === a && y === b) || (x === b && y === a));

const eqText = (oldText, newText) => {
  if (oldText === newText) return true;
  const t = legacyDict[oldText];
  return !!t && t === newText;
};

// agent-browser eval 返回的是「JSON 字符串」⇒ 采集脚本写进 jsonl 的 fp 字段
// 本身还是一层 JSON 文本（双层编码）。这里必须再 parse 一次，
// 否则 fp 是字符串，o[d] 全是 undefined ⇒ 每个维度都会误报成「ui2 缺失」。
const parseFp = (v) => {
  if (v && typeof v === 'object') return v;
  if (typeof v === 'string') {
    try { return JSON.parse(v); } catch (e) { return null; }
  }
  return null;
};

const load = (p) => {
  const out = new Map();
  let bad = 0;
  for (const line of fs.readFileSync(p, 'utf8').split('\n')) {
    if (!line.trim()) continue;
    try {
      const o = JSON.parse(line);
      const fp = parseFp(o.fp);
      if (!fp) { bad++; continue; }
      out.set(o.route, fp);
    } catch (e) { bad++; }
  }
  if (bad) console.error(`⚠ ${p}: ${bad} 行解析失败/空指纹，已跳过`);
  return out;
};
const oldFp = load(process.argv[2] || '.local/fp-old.jsonl');
const newFp = load(process.argv[3] || '.local/fp-new.jsonl');

const DIMS = ['headings', 'buttons', 'headers', 'labels', 'options', 'placeholders', 'links', 'icons'];
let totalMissing = 0;
const report = [];

for (const [route, o] of oldFp) {
  const n = newFp.get(route);
  if (!n) { report.push(`\n[${route}] ⚠ ui2 未采集到`); continue; }
  const rows = [];
  for (const d of DIMS) {
    const os = new Set(o[d] || []);
    const ns = new Set(n[d] || []);
    // 「旧版有 ui2 无」判定时，把 ui2 里**等价译文**的条目也算已覆盖：
    //   旧版 X（硬编码英文）≡ ui2 译文 Y，当且仅当 旧词典[X] === Y。
    const covered = (x) => ns.has(x) || [...ns].some((y) => eqText(x, y) || whitelisted(x, y));
    const miss = [...os].filter(x => !covered(x));
    const extra = [...ns].filter(y => ![...os].some((x) => eqText(x, y)));
    if (miss.length) rows.push({ d, miss, extra });
  }
  if (rows.length) {
    totalMissing += rows.reduce((a, r) => a + r.miss.length, 0);
    report.push(`\n[${route}]`);
    for (const r of rows) {
      report.push(`   ${r.d}: 旧版有 ui2 无 → ${r.miss.map(x => JSON.stringify(x)).join(' | ')}`);
      if (r.extra.length) report.push(`      ui2 额外 → ${r.extra.map(x => JSON.stringify(x)).join(' | ')}`);
    }
  }
}
console.log('=========================================================');
console.log('运行时能力差分（旧版 index.html vs ui2，同一容器同一后端）');
console.log('=========================================================');
console.log(report.join('\n') || '（全部路由零差异）');
console.log('');
console.log(`旧版有而 ui2 无的可见能力条目合计：${totalMissing}`);
console.log('=========================================================');
