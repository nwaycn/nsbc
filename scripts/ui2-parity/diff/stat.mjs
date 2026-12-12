#!/usr/bin/env node
// 统计/指标区叶子文本差分：比两版同一路由主内容区渲染出的叶子文本集合（含数值）。
// 补的是「所有维度都把纯数字当易变值过滤掉」的盲区：
// 若 ui2 取错后端字段名，统计卡会渲染成 0/—，而其它维度完全看不出来。
import fs from 'node:fs';

const parseFp = (v) => {
  if (Array.isArray(v)) return v;
  if (v && typeof v === 'object') return [];
  if (typeof v === 'string') {
    try { const r = JSON.parse(v); return Array.isArray(r) ? r : []; } catch { return []; }
  }
  return [];
};

const load = (p) => {
  const out = new Map();
  let bad = 0;
  for (const line of fs.readFileSync(p, 'utf8').split('\n')) {
    if (!line.trim()) continue;
    let o;
    try { o = JSON.parse(line); } catch { bad++; continue; }
    const fp = parseFp(o.fp);
    if (!fp.length) { bad++; continue; }
    out.set(o.route, fp);
  }
  if (bad) console.error(`⚠ ${p}: ${bad} 行解析失败/空指纹`);
  return out;
};

// 时间戳/时长/倒计时这类每分钟都在变的值 ⇒ 归一化后再比
const normalizeVolatile = (s) =>
  String(s)
    .replace(/\d{2}:\d{2}(:\d{2})?/g, 'HH:MM:SS')
    .replace(/\d+[hms](\d+[hms])*/g, 'DUR')
    .replace(/\b\d+\b/g, 'N');

const oldM = load(process.argv[2] || '.local/stat-old.jsonl');
const newM = load(process.argv[3] || '.local/stat-new.jsonl');

let issues = 0;
for (const [route, o] of oldM) {
  const n = newM.get(route);
  if (!n) { console.log(`[${route}] ⚠ ui2 未采集`); issues++; continue; }
  const norm = (arr) => new Set(arr.map((x) => normalizeVolatile(x)));
  const O = norm(o), N = norm(n);
  const miss = [...O].filter((x) => !N.has(x));
  const extra = [...N].filter((x) => !O.has(x));
  if (miss.length || extra.length) {
    issues++;
    console.log(`\n### ${route}`);
    if (miss.length) console.log(`   旧有 ui2 无: ${miss.map((x) => JSON.stringify(x)).join(' | ')}`);
    if (extra.length) console.log(`   ui2 额外  : ${extra.map((x) => JSON.stringify(x)).join(' | ')}`);
  } else {
    console.log(`[OK] ${route}  ${o.length} 条叶子文本一致（已归一化时间/数值）`);
  }
}
console.log(`\n存在差异的路由数: ${issues}`);
