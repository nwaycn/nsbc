#!/usr/bin/env node
// 运行时能力指纹采集器（CDP 直连版）
//
// 为什么不用 agent-browser：
//   agent-browser 的 open/eval 都会等「网络空闲」，而本 UI 常驻 SSE 长连接
//   （/calls/stream）⇒ 网络永远不空闲 ⇒ 每次调用硬等 23s~36s 到超时。
//   实测：open 一次 23s；换路由后再 eval 一次 8s；58 次抓取 = 20 分钟以上。
// 现在：CDP WebSocket 直连，一次建连，全程往返毫秒级；
//   每版只整页加载 1 次，之后纯 SPA 内换路由（旧版 hash / 新版 history）。
//
// 用法: node collect.mjs <probe.js> "<routes space separated>" <out.jsonl>
import fs from 'node:fs';

const CDP_HTTP = process.env.CDP_HTTP || 'http://127.0.0.1:9334';
const BASE_OLD = process.env.BASE_OLD || 'http://127.0.0.1:18443/index.html';
const BASE_NEW = process.env.BASE_NEW || 'http://127.0.0.1:18443/ui2';

const [, , probePath, routesArg, outPath, whichArg] = process.argv;
const which = (whichArg || 'old,new').split(',');              // old / new / old,new
const routes = (routesArg || '').split(/\s+/).filter(Boolean);
const probeSrc = fs.readFileSync(probePath, 'utf8');
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// ---- 极简 CDP 客户端 ----
class Cdp {
  constructor(ws) {
    this.ws = ws; this.id = 0; this.pending = new Map(); this.handlers = new Map();
    ws.addEventListener('message', (ev) => {
      const m = JSON.parse(ev.data);
      if (m.id && this.pending.has(m.id)) {
        const { resolve, reject } = this.pending.get(m.id);
        this.pending.delete(m.id);
        if (m.error) reject(new Error(m.method + ' ' + JSON.stringify(m.error)));
        else resolve(m.result);
      } else if (m.method) {
        const h = this.handlers.get(m.method);
        if (h) h(m.params);
      }
    });
  }
  send(method, params = {}, timeout = 30000) {
    const id = ++this.id;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject });
      this.ws.send(JSON.stringify({ id, method, params }));
      const t = setTimeout(() => {
        if (this.pending.has(id)) { this.pending.delete(id); reject(new Error('timeout ' + method)); }
      }, timeout);
      const orig = this.pending.get(id);
      this.pending.set(id, {
        resolve: (v) => { clearTimeout(t); orig.resolve(v); },
        reject: (e) => { clearTimeout(t); orig.reject(e); },
      });
    });
  }
  once(method, timeout = 25000) {
    return new Promise((resolve) => {
      const t = setTimeout(() => { this.handlers.delete(method); resolve(null); }, timeout);
      this.handlers.set(method, (p) => { clearTimeout(t); this.handlers.delete(method); resolve(p); });
    });
  }
  async evaluate(expression, timeout = 60000) {
    const r = await this.send('Runtime.evaluate', {
      expression, returnByValue: true, awaitPromise: true,
    }, timeout);
    if (r.exceptionDetails) {
      throw new Error('eval: ' + JSON.stringify(r.exceptionDetails).slice(0, 300));
    }
    return r.result.value;
  }
}

// 采集器必须**独占一个标签页**。
// 教训（实测）：早先版本用 /json 里第一个 page 目标，于是和同一浏览器里的其它客户端
// （agent-browser 会话、诊断脚本）抢同一个标签 —— 对方一导航，我这边正在 await 的
// Runtime.evaluate 因执行上下文被销毁而永远等不到回包 ⇒ 表现为「某路由卡住 60 秒」。
// 真相是应用根本没卡（干净环境复验：两版切到未知路由后都正常响应、marker 存活）。
// ⇒ 改成自己 PUT /json/new 开一个专用标签，用完关掉。
async function openPage() {
  const tab = await (await fetch(`${CDP_HTTP}/json/new?${encodeURIComponent('about:blank')}`, { method: 'PUT' })).json();
  if (!tab || !tab.webSocketDebuggerUrl) throw new Error('开不出专用标签页');
  const ws = new WebSocket(tab.webSocketDebuggerUrl);
  await new Promise((res, rej) => {
    ws.addEventListener('open', res, { once: true });
    ws.addEventListener('error', rej, { once: true });
  });
  const cdp = new Cdp(ws);
  await cdp.send('Page.enable');
  await cdp.send('Runtime.enable');
  return { cdp, tabId: tab.id };
}

// 等主内容区渲染稳定（文本长度连续两次相同且 > 20）
//
// ⚠ 探针必须用括号包住：探针文件首行是注释，而 `return ${probe}` 会被换行截断 ——
//   JS 的 ASI 会把 `return` 提前结束，函数返回 undefined（实测踩过：58 行数据
//   全部没有 fp 字段，而脚本却"成功"了）。写成 `return (${probe})` 才安全。
const READY = `(async () => {
  const sleep = (ms) => new Promise(r => setTimeout(r, ms));
  let last = -1, stable = 0;
  for (let i = 0; i < 80; i++) {
    const el = document.querySelector('main') || document.querySelector('#app');
    const n = (el ? el.innerText : '').length;
    if (n > 20 && n === last) { if (++stable >= 2) break; } else { stable = 0; last = n; }
    await sleep(100);
  }
  return (${probeSrc});
})()`;

async function collect(cdp, version) {
  const base = version === 'old' ? BASE_OLD : BASE_NEW;
  const first = routes[0];
  const url = version === 'old' ? `${base}#/${first}` : `${base}/${first}`;

  const loaded = cdp.once('Page.loadEventFired', 30000);
  await cdp.send('Page.navigate', { url });
  await loaded;
  await cdp.evaluate('1');          // 等执行上下文就绪
  await sleep(1200);

  const rows = [];
  for (const r of routes) {
    const t0 = Date.now();
    const nav = version === 'old'
      ? `location.hash = '#/${r}'; 1`
      : `history.pushState({}, '', '/ui2/${r}'); window.dispatchEvent(new PopStateEvent('popstate')); 1`;
    try {
      await cdp.evaluate(nav);
      const raw = await cdp.evaluate(READY);
      let fp = null;
      try { fp = typeof raw === 'string' ? JSON.parse(raw) : raw; } catch (e) { fp = null; }
      rows.push({ route: r, fp });
      console.log(`  [${version}] ${r}  ${Date.now() - t0}ms  ${fp === null ? '⚠ 无指纹' : 'ok'}`);
    } catch (e) {
      // 单个路由失败不能拖垮整个维度：记下来当作「该版本在这一页没有可用渲染」的发现。
      // 实测：旧版遇到不存在的 hash 路由（route-groups）会把主线程卡住 ⇒ evaluate 超时。
      rows.push({ route: r, fp: null, err: String(e.message || e).slice(0, 120) });
      console.log(`  [${version}] ${r}  ${Date.now() - t0}ms  ✗ 失败: ${String(e.message || e).slice(0, 90)}`);
    }
  }
  return rows;
}

const { cdp, tabId } = await openPage();
try {
  const out = [];
  if (which.includes('old')) out.push(...(await collect(cdp, 'old')));
  if (which.includes('new')) out.push(...(await collect(cdp, 'new')));
  const lines = out.map((o) => JSON.stringify(o)).join('\n') + '\n';
  fs.writeFileSync(outPath, lines);
  // 数据有效性闸：空/无效指纹必须硬失败。
  // 「采集成功但数据全空」是对账闸最危险的失败模式 —— 比对会得出「全部等价」的假结论。
  // 区分两种情况：全部失败 = 采集器/探针坏了（硬失败）；部分失败 = 某些路由在该版本
  // 本来就渲染不出来（属于发现，不是工具故障）。
  const bad = out.filter((o) => o.fp === null || o.fp === undefined);
  const empty = out.filter((o) => Array.isArray(o.fp) && o.fp.length === 0);
  console.log(`${outPath}: ${out.length} 行（无指纹 ${bad.length} 条 / 空指纹 ${empty.length} 条）`);
  if (bad.length) {
    console.error('   无指纹路由：' + bad.map((o) => o.route + (o.err ? '（' + o.err + '）' : '')).join(', '));
  }
  if (out.length && bad.length === out.length) {
    console.error('❌ 全部路由都没拿到指纹 —— 采集器或探针有问题，不能拿这份数据下结论');
    process.exitCode = 1;
  }
} finally {
  cdp.ws.close();
  // 关掉专用标签，别给浏览器留垃圾标签
  try { await fetch(`${CDP_HTTP}/json/close/${tabId}`); } catch (e) {}
}
