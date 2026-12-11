#!/usr/bin/env node
// 表格数据级差分：比对两版同一路由表格的「列头 + 行签名集合」。
// 用法：node .local/diff-table.mjs <old.jsonl> <new.jsonl>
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

const oldM = load(process.argv[2] || '.local/tbl-old.jsonl');
const newM = load(process.argv[3] || '.local/tbl-new.jsonl');

let issues = 0;
for (const [route, o] of oldM) {
  const n = newM.get(route);
  if (!n) { console.log(`[${route}] ⚠ ui2 未采集`); issues++; continue; }
  const oHeads = o.map((t) => t.heads.join('|'));
  const nHeads = n.map((t) => t.heads.join('|'));
  const headMiss = oHeads.filter((h) => !nHeads.includes(h));
  const headExtra = nHeads.filter((h) => !oHeads.includes(h));
  // 行签名集合（跨所有表合并）
  const oRows = new Set(o.flatMap((t) => t.rows));
  const nRows = new Set(n.flatMap((t) => t.rows));
  const rowMiss = [...oRows].filter((r) => !nRows.has(r));
  const rowExtra = [...nRows].filter((r) => !oRows.has(r));
  if (headMiss.length || headExtra.length || rowMiss.length) {
    issues++;
    console.log(`\n### ${route}`);
    if (headMiss.length) console.log(`   列头 旧有 ui2 无: ${headMiss.map((h) => JSON.stringify(h)).join(' | ')}`);
    if (headExtra.length) console.log(`   列头 ui2 额外  : ${headExtra.map((h) => JSON.stringify(h)).join(' | ')}`);
    if (rowMiss.length) console.log(`   行 旧有 ui2 无 (${rowMiss.length}): ${rowMiss.slice(0, 6).map((r) => JSON.stringify(r)).join('\n       ')}`);
    if (rowExtra.length) console.log(`   行 ui2 额外   (${rowExtra.length}): ${rowExtra.slice(0, 6).map((r) => JSON.stringify(r)).join('\n       ')}`);
  }
}
console.log(`\n存在数据级差异的路由数: ${issues}`);
