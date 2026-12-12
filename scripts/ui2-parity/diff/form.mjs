#!/usr/bin/env node
// 表单默认值差分比对：读 .local/form-old.jsonl / .local/form-new.jsonl，输出差异。
import fs from 'node:fs';

// 同 diff-fingerprint.mjs：fp 是双层编码的 JSON 文本，必须再 parse 一次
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
  if (!fs.existsSync(p)) return out;
  let bad = 0;
  for (const line of fs.readFileSync(p, 'utf8').split('\n')) {
    const t = line.trim();
    if (!t) continue;
    let o;
    try { o = JSON.parse(t); } catch { bad++; continue; }
    const fp = parseFp(o.fp);
    if (!fp.length) { bad++; continue; }
    out.set(o.route, fp);
  }
  if (bad) console.error(`⚠ ${p}: ${bad} 行解析失败/空指纹，已跳过`);
  return out;
};

const oldM = load('.local/form-old.jsonl');
const newM = load('.local/form-new.jsonl');

// Element Plus 给没有显式 name/label 的控件自动生成 el-id-<seq>-<n>，
// 两版的 seq 必然不同（渲染顺序/实例数不同）⇒ 直接按 id 配对全是噪声。
// 归一化成 el-id-# 后按**多重集**比较（数量 + 取值集合）。
const normKey = (k) => k.replace(/el-id-\d+-\d+/g, 'el-id-#');

const routes = [...new Set([...oldM.keys(), ...newM.keys()])];
let total = 0;

const group = (rows) => {
  const g = new Map();
  for (const r of rows) {
    const k = normKey(r.k);
    if (!g.has(k)) g.set(k, []);
    g.get(k).push(r);
  }
  return g;
};

const sig = (r) => [r.v, r.x, r.req, r.min, r.max].join('|');

for (const r of routes) {
  const og = group(oldM.get(r) || []);
  const ng = group(newM.get(r) || []);
  const diffs = [];
  for (const k of new Set([...og.keys(), ...ng.keys()])) {
    const a = og.get(k) || [];
    const b = ng.get(k) || [];
    const as = a.map(sig).sort();
    const bs = b.map(sig).sort();
    const onlyOld = as.filter((x) => !bs.includes(x));
    const onlyNew = bs.filter((x) => !as.includes(x));
    const cntDiff = a.length !== b.length;
    if (onlyOld.length || onlyNew.length || cntDiff) {
      diffs.push(`  ${k}  数量 旧=${a.length} 新=${b.length}`);
      if (onlyOld.length) diffs.push(`      仅旧版取值: ${[...new Set(onlyOld)].map((x) => JSON.stringify(x)).join(' | ')}`);
      if (onlyNew.length) diffs.push(`      仅新版取值: ${[...new Set(onlyNew)].map((x) => JSON.stringify(x)).join(' | ')}`);
    }
  }
  if (diffs.length) {
    total += diffs.length;
    console.log(`\n### ${r}  (${diffs.length} 处)`);
    console.log(diffs.join('\n'));
  }
}
console.log(`\n合计差异: ${total}`);
