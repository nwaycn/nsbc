#!/usr/bin/env node
// 从旧版词典 web/static/js/lang-zh.js 生成 legacy-dict.json（纯 key→value 映射）。
//
// 用途：运行时能力差分里做「等价归一」。
//   旧版有些文案是硬编码英文（没走 t()），但旧词典里其实有对应中文；
//   ui2 走了 t() ⇒ 渲染成中文 ⇒ 纯文本比对会把它们误判成「旧版有 ui2 无」。
//   规则：若 ui2 的文本 Y 恰好等于旧词典里 X 的译文，则 X ≡ Y（能力等价，不算差异）。
//
// 用法: node build-legacy-dict.mjs <lang-zh.js> <out.json>
import fs from 'node:fs';

const [, , srcPath, outPath] = process.argv;
const src = fs.readFileSync(srcPath, 'utf8');

const start = src.indexOf('{');
const end = src.lastIndexOf('}');
if (start < 0 || end < 0) { console.error('未找到词典对象'); process.exit(1); }
const body = src.slice(start + 1, end);

// 键和值都是单引号字符串（内部单引号已转义）
const re = /'((?:[^'\\]|\\.)*)'\s*:\s*'((?:[^'\\]|\\.)*)'/g;
const dict = {};
let m;
while ((m = re.exec(body)) !== null) {
  const unq = (s) => s.replace(/\\'/g, "'").replace(/\\\\/g, '\\');
  dict[unq(m[1])] = unq(m[2]);
}

fs.writeFileSync(outPath, JSON.stringify(dict, null, 0));
console.log(`${outPath}: ${Object.keys(dict).length} 条`);
