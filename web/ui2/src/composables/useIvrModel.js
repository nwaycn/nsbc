// IVR 菜单数据模型：常量、节点规范化/序列化、树索引、引用统计。
// 设计器、校验、画布三处共用这一份模型，避免各写一套判断导致口径不一致。
// 数据模型：ivr_menus.nodes_json = 节点数组（扁平存储 + 名称跳转）
//   parent  仅用于树状编排展示；运行期仍靠 choices(act=submenu,arg=节点名) 跳转
//   type    menu=按键菜单（缺省）/ collect=收号转接（“请输入分机号”）
// 兼容：没有 parent 的旧数据按子菜单引用关系自动推断层级；没有 type 的按按键菜单处理。

import { t } from '@/stores/i18n.js';

export const DIGITS = ['0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '*', '#'];

/* 核心侧字段上限（src/include/ivr.h）：C 的 jstr 按 cap-1 静默截断、不报错，
 * 超长会在核心里变成另一个名字/路径 → 跳转断链、放音失败。这里提前拦住。 */
export const MAX_NAME_LEN = 31;     /* IVR_NAME_MAX=32 含终止符 */
export const MAX_CLIP_LEN = 127;    /* IVR_PROMPT_MAX=128 */
export const MAX_URL_LEN = 191;     /* IVR_HTTP_URL_MAX=192 */
export const MAX_PREFIX_LEN = 15;   /* collect_prefix[16] */

export const ACTS = [
  { value: 'submenu' },
  { value: 'collect' },
  { value: 'transfer' },
  { value: 'play' },
  { value: 'hangup' },
  { value: 'voicemail' },
  { value: 'http_query' },
];
export const FALLBACK_ACTS = [
  { value: 'play' },
  { value: 'transfer' },
  { value: 'hangup' },
];

/* 动作类型 → 显示名。必须在调用点求值：模块顶层求值会把语言固化成初始值，
   切换语言后 el-option / title 不会刷新。 */
export function actLabel(value) {
  switch (value) {
    case 'submenu':    return t('Submenu');
    case 'collect':    return t('Collect digits and transfer (enter the extension)');
    case 'transfer':   return t('Transfer to extension');
    case 'play':       return t('Playback');
    case 'hangup':     return t('Hang up');
    case 'voicemail':  return t('Voicemail');
    case 'http_query': return t('HTTP query');
    default:           return value || '';
  }
}

/* 动作类型配色：按键行左侧圆点用（扫视时快速区分跳转/转接/放音/挂断） */
export const ACT_DOT = {
  submenu:    'bg-blue-500',
  collect:    'bg-amber-500',
  transfer:   'bg-emerald-500',
  play:       'bg-violet-500',
  hangup:     'bg-slate-400',
  voicemail:  'bg-cyan-500',
  http_query: 'bg-indigo-500',
};

// 仓库自带 prompts/ivr/ 下的语音（scripts/gen_ivr_prompts.ps1 生成）。
// 父组件传入语音库时以语音库为准，这里只作兜底/说明用。
// 函数而非常量：标签需要跟随语言切换重新求值。
export function defaultPrompts() {
  return [
    { value: 'ivr/welcome.wav',        label: 'ivr/welcome.wav — ' + t('main menu welcome') },
    { value: 'ivr/menu_sales.wav',     label: 'ivr/menu_sales.wav — ' + t('sales submenu') },
    { value: 'ivr/menu_support.wav',   label: 'ivr/menu_support.wav — ' + t('support submenu') },
    { value: 'ivr/menu_operator.wav',  label: 'ivr/menu_operator.wav — ' + t('operator submenu') },
    { value: 'ivr/invalid.wav',        label: 'ivr/invalid.wav — ' + t('invalid input') },
    { value: 'ivr/timeout.wav',        label: 'ivr/timeout.wav — ' + t('timeout') },
    { value: 'ivr/transferring.wav',   label: 'ivr/transferring.wav — ' + t('transferring') },
    { value: 'ivr/goodbye.wav',        label: 'ivr/goodbye.wav — ' + t('goodbye') },
  ];
}

let _uid = 0;
export const nid = (p) => p + (++_uid);

export function normalizeNode(n) {
  const isCollect = n.type === 'collect';
  return {
    _id: nid('n'),
    name: n.name || '',
    parent: n.parent || '',
    kind: isCollect ? 1 : 0,
    prompt: n.prompt || '',
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    collect_min_digits: Number(n.collect_min_digits) || 1,
    collect_max_digits: Number(n.collect_max_digits) || 4,
    collect_terminator: typeof n.collect_terminator === 'string' ? n.collect_terminator : '#',
    collect_prefix: n.collect_prefix || '',
    collect_finish: (n.collect_finish === 'http' || n.collect_finish === 'http_transfer') ? 1
                  : n.collect_finish === 'http_notify' ? 2
                  : n.collect_finish === 'http_menu' ? 3 : 0,
    collect_http_url: n.collect_http_url || '',
    collect_http_insecure: n.collect_http_insecure ? 1 : 0,
    collect_prompt: n.collect_prompt || '',
    collect_http_prompt: n.collect_http_prompt || '',
    collect_hangup_prompt: n.collect_hangup_prompt || '',
    collect_ringback: Number(n.collect_ringback) === 0 ? 0 : 1,
    collect_fail_prompt: n.collect_fail_prompt || '',
    collect_fail_goto: n.collect_fail_goto || '',
    collect_next_node: n.collect_next_node || '',
    choices: (n.choices || []).map(c => ({
      _cid: nid('c'),
      key: c.key || '1',
      act: c.act || c.action?.act || 'transfer',
      arg: c.arg || c.action?.arg || '',
    })),
    timeout_action: { act: n.timeout_action?.act || 'hangup', arg: n.timeout_action?.arg || '' },
    invalid_action: { act: n.invalid_action?.act || 'hangup', arg: n.invalid_action?.arg || '' },
  };
}

// 拖拽用的 _id/_cid 不能写进 JSON（C 侧解析不认，且会撑大配置）
export function cleanNode(n) {
  const out = {
    name: n.name,
    type: n.kind === 1 ? 'collect' : 'menu',
    parent: n.parent || '',
    prompt: n.prompt,
    initial_timeout_s: Number(n.initial_timeout_s) || 5,
    interdigit_timeout_s: Number(n.interdigit_timeout_s) || 3,
    max_retries: Number(n.max_retries) || 3,
    choices: n.choices.map(c => ({ key: c.key, act: c.act, arg: c.arg })),
    timeout_action: { act: n.timeout_action.act, arg: n.timeout_action.arg },
    invalid_action: { act: n.invalid_action.act, arg: n.invalid_action.arg },
  };
  if (n.kind === 1) {
    out.collect_min_digits = Number(n.collect_min_digits) || 1;
    out.collect_max_digits = Number(n.collect_max_digits) || 1;
    out.collect_terminator = n.collect_terminator || '';
    out.collect_prefix = n.collect_prefix || '';
    out.collect_finish = n.collect_finish === 1 ? 'http_transfer'
                       : n.collect_finish === 2 ? 'http_notify'
                       : n.collect_finish === 3 ? 'http_menu' : 'transfer';
    out.collect_http_url = n.collect_http_url || '';
    out.collect_http_insecure = n.collect_http_insecure ? 1 : 0;
    out.collect_prompt = n.collect_prompt || '';
    out.collect_http_prompt = n.collect_http_prompt || '';
    out.collect_hangup_prompt = n.collect_hangup_prompt || '';
    out.collect_ringback = Number(n.collect_ringback) === 0 ? 0 : 1;
    out.collect_fail_prompt = n.collect_fail_prompt || '';
    out.collect_fail_goto = n.collect_fail_goto || '';
    out.collect_next_node = n.collect_next_node || '';
  }
  return out;
}

export function parseIn(raw) {
  let arr = [];
  try {
    if (Array.isArray(raw)) arr = raw;
    else if (raw && typeof raw === 'object') arr = Array.isArray(raw.nodes) ? raw.nodes : [];
    else if (typeof raw === 'string' && raw.trim().startsWith('[')) arr = JSON.parse(raw);
  } catch (e) { arr = []; }
  if (!Array.isArray(arr)) return [];
  // 兼容旧扁平格式（只有 key/act/arg 的选项列表）→ 还原成单个 main 节点
  if (arr.length && !('name' in arr[0] || 'choices' in arr[0] || 'prompt' in arr[0])) {
    return [{
      name: 'main', prompt: '',
      choices: arr.map(o => ({ key: o.key || '1', act: o.act || o.action?.act || 'transfer', arg: o.arg || o.target || '' })),
      timeout_action: { act: 'hangup', arg: '' },
      invalid_action: { act: 'hangup', arg: '' },
    }];
  }
  return arr;
}

export function normJson(arr) {
  return JSON.stringify((Array.isArray(arr) ? arr : []).map(cleanNode));
}

export function nodeLabel(n) {
  return `${n.name || t('(unnamed)')} · ${n.kind === 1 ? t('collect') : t('menu')}`;
}

export function argHint(act) {
  if (act === 'transfer') return t('Extension / queue, e.g. 1000');
  if (act === 'submenu') return t('Target node name');
  if (act === 'collect') return t('Collect node name (enter the extension)');
  if (act === 'play') return t('Audio file, e.g. ivr/invalid.wav');
  if (act === 'http_query') return 'URL';
  if (act === 'voicemail') return t('Mailbox number');
  return '';
}

export function finishLabel(f) {
  if (f === 1) return t('Transfer after HTTP');
  if (f === 2) return t('Hang up after HTTP');
  if (f === 3) return t('Enter menu after HTTP');
  return t('Transfer');
}

/* ===== 树结构 =====
 * parent 显式优先；旧数据没有 parent 时按「子菜单引用」推断：被谁引用就挂谁下面。
 * 循环引用 / 找不到上级时挂到根层，渲染用 visited 防死循环。 */
export function buildTree(list) {
  const named = (list || []).filter(n => n.name);
  const byName = new Map();
  named.forEach(n => { if (!byName.has(n.name)) byName.set(n.name, n); });

  const inbound = new Map();
  for (const n of named) {
    for (const c of n.choices || []) {
      if (c.act === 'submenu' && c.arg && c.arg !== n.name && !inbound.has(c.arg))
        inbound.set(c.arg, n.name);
    }
  }

  const parentOf = new Map();
  const derived = new Set();   // 来自 inbound 兜底的父级（环冲突时优先断开这一条）
  for (const n of named) {
    let p = n.parent;
    if (!p || p === n.name || !byName.has(p)) {
      p = inbound.get(n.name) || '';
      if (p) derived.add(n.name);
    }
    if (p && p !== n.name && byName.has(p)) parentOf.set(n.name, p);
    else parentOf.set(n.name, '');
  }

  /* 断环：派生父级会和显式父级互相咬住。
     典型：入口 main 的 parent 为空，子菜单 sales 的“* 返回上级”指回 main
     ⇒ inbound(main)=sales ⇒ parentOf: main→sales→main。
     不断开的话 nodePath 会沿环跑满 guard 次数，面包屑出现 main sales main sales… 的重复串。 */
  for (const start of parentOf.keys()) {
    const chain = [];
    const seen = new Set();
    let cur = start;
    while (cur && !seen.has(cur)) {
      seen.add(cur);
      chain.push(cur);
      cur = parentOf.get(cur) || '';
    }
    if (!cur) continue;                                    // 走到根，无环
    const ring = chain.slice(chain.indexOf(cur));          // 环上的节点（顺序即父级方向）
    const victim = ring.find(x => derived.has(x)) || ring[ring.length - 1];
    parentOf.set(victim, '');
    derived.delete(victim);
  }

  const childrenOf = new Map();
  const roots = [];
  for (const n of named) {
    const p = parentOf.get(n.name) || '';
    if (p && byName.has(p)) {
      if (!childrenOf.has(p)) childrenOf.set(p, []);
      childrenOf.get(p).push(n);
    } else {
      parentOf.set(n.name, '');
      roots.push(n);
    }
  }
  return { byName, childrenOf, parentOf, roots };
}

/* DFS 展开成可见行：折叠态 + 搜索（搜索时忽略折叠） */
export function buildRows(list, entryName, collapsed, query) {
  const { childrenOf, roots } = buildTree(list);
  const out = [];
  const visited = new Set();
  const q = (query || '').trim();
  const walk = (n, depth) => {
    if (!n || visited.has(n._id)) return;
    visited.add(n._id);
    const kids = childrenOf.get(n.name) || [];
    out.push({ node: n, depth, hasChildren: kids.length > 0 });
    if (q || !collapsed.has(n.name)) kids.forEach(k => walk(k, depth + 1));
  };
  const entry = (list || []).find(n => n.name === entryName);
  if (entry) walk(entry, 0);
  roots.forEach(r => walk(r, 0));
  // 循环引用等导致从入口不可达的节点也展示出来（在根层）
  (list || []).forEach(n => { if (!visited.has(n._id)) walk(n, 0); });
  return out;
}

/* 引用统计：被引次数 + 自环按键数（树行徽标用） */
export function refStats(list) {
  const count = new Map();
  const selfLoop = new Map();
  const bump = (name) => { if (name) count.set(name, (count.get(name) || 0) + 1); };
  for (const n of list || []) {
    if (n.parent) bump(n.parent);
    for (const c of n.choices || []) {
      if (c.act !== 'submenu' && c.act !== 'collect') continue;
      if (c.arg && c.arg === n.name) selfLoop.set(n.name, (selfLoop.get(n.name) || 0) + 1);
      else bump(c.arg);
    }
    bump(n.collect_next_node);
    bump(n.collect_fail_goto);
  }
  return { count, selfLoop };
}

/* 从入口 BFS：运行期只认跳转，parent 仅影响编排展示 ⇒ 不可达节点永远不会被呼入 */
export function reachableFrom(list, entryName) {
  const reachable = new Set();
  const byName = new Map();
  (list || []).forEach(n => { if (n.name && !byName.has(n.name)) byName.set(n.name, n); });
  if (!byName.has(entryName)) return reachable;
  const q = [entryName];
  reachable.add(entryName);
  while (q.length) {
    const x = byName.get(q.shift());
    const next = [];
    for (const c of x.choices || []) {
      if ((c.act === 'submenu' || c.act === 'collect') && byName.has(c.arg)) next.push(c.arg);
    }
    if (x.collect_next_node && byName.has(x.collect_next_node)) next.push(x.collect_next_node);
    if (x.collect_fail_goto && byName.has(x.collect_fail_goto)) next.push(x.collect_fail_goto);
    for (const t of next) {
      if (!reachable.has(t)) { reachable.add(t); q.push(t); }
    }
  }
  return reachable;
}

/* 从入口到指定节点的路径（面包屑用） */
export function nodePath(list, name) {
  const { byName, parentOf } = buildTree(list);
  const out = [];
  const seen = new Set();   // buildTree 已断环，这里再兜一层：数据异常时也不能重复上溯
  let cur = byName.get(name);
  while (cur && !seen.has(cur.name)) {
    seen.add(cur.name);
    out.unshift(cur.name);
    const p = parentOf.get(cur.name) || '';
    cur = p ? byName.get(p) : null;
  }
  return out;
}
