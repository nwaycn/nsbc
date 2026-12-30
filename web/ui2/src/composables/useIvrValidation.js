// IVR 校验：唯一错误源。issues 是扁平列表（底部兜底展示 + 保存阻断），
// byNode 按节点名聚合，供菜单树徽标 / 按键行内联 / 画布节点角标共用。
//
// 文案约定：一律使用 tpl() 的「整句模板 + {占位符}」，不做「片段 + 变量」拼接 ——
// 拼接会让中文语序错乱（英文把名词放中间，中文要放前面）。
import { computed } from 'vue';
import { t, tpl } from '@/stores/i18n.js';
import {
  buildRows, defaultPrompts, reachableFrom, MAX_NAME_LEN, MAX_CLIP_LEN, MAX_URL_LEN, MAX_PREFIX_LEN,
} from './useIvrModel';

/**
 * @param {Object} src
 * @param {import('vue').Ref} src.nodes      设计器节点数组
 * @param {import('vue').ComputedRef<string>} src.entryNode 入口节点名
 * @param {import('vue').ComputedRef<Array>} src.prompts  语音库（[{value,label,meta}]），可能为空
 */
export function useIvrValidation({ nodes, entryNode, prompts }) {
  const promptList = computed(() => {
    const lib = prompts.value || [];
    return lib.length ? lib : defaultPrompts();
  });

  /* 每条 issue：{ level:'error'|'warn', msg, name, key? }。key 有值表示是某个按键上的问题 */
  const issues = computed(() => {
    const out = [];
    const push = (level, msg, name, key) => out.push({ level, msg, name: name || '', key: key || '' });
    const list = nodes.value || [];
    const names = list.map(n => n.name).filter(Boolean);
    const dupNames = names.filter((n, i) => names.indexOf(n) !== i);
    if (dupNames.length)
      push('error', tpl('Duplicate node names: {names}', {
        names: [...new Set(dupNames)].join(', '),
      }), dupNames[0]);
    if (list.some(n => !n.name))
      push('error', t('An unnamed node exists: the node name is the reference key for the entry and for jumps, it must be filled in'));
    if (!names.includes(entryNode.value))
      push('error', tpl('Entry node "{node}" does not exist, click a node star to set it again', {
        node: entryNode.value || 'main',
      }));

    /* 语音库已加载时才检查缺失语音，避免列表未拉取时误报 */
    const clipKnown = (prompts.value && prompts.value.length)
      ? new Set(promptList.value.map(p => p.value)) : null;

    /* 从入口 BFS：运行期只认跳转，parent 仅影响编排展示 ⇒ 不可达节点永远不会被呼入 */
    const byName = new Map();
    list.forEach(n => { if (n.name && !byName.has(n.name)) byName.set(n.name, n); });
    const reachable = reachableFrom(list, entryNode.value);

    list.forEach(n => {
      const label = n.name || t('(unnamed)');
      if (n.parent && !names.includes(n.parent))
        push('warn', tpl('Node "{node}" has a parent menu "{parent}" that does not exist, it is attached to the root level for now', {
          node: label, parent: n.parent,
        }), n.name);
      /* 核心侧字段长度：C 的 jstr 静默截断，超长会导致断链 / 放音失败 */
      if ((n.name || '').length > MAX_NAME_LEN)
        push('error', tpl('The node name "{prefix}…" exceeds {max} characters (the core truncates it and jumps break)', {
          prefix: n.name.slice(0, 12), max: MAX_NAME_LEN,
        }), n.name);
      const longClips = [
        n.prompt, n.collect_prompt, n.collect_http_prompt, n.collect_hangup_prompt, n.collect_fail_prompt,
        ...(n.choices || []).filter(c => c.act === 'play').map(c => c.arg),
        n.timeout_action && n.timeout_action.act === 'play' ? n.timeout_action.arg : '',
        n.invalid_action && n.invalid_action.act === 'play' ? n.invalid_action.arg : '',
      ].filter(v => v && v.length > MAX_CLIP_LEN);
      if (longClips.length)
        push('error', tpl('The prompt path of node "{node}" exceeds the prompt path length limit of {max} characters (the core truncates it → playback fails and the call hangs up)', {
          node: label, max: MAX_CLIP_LEN,
        }), n.name);

      if (n.name && byName.size > 1 && !reachable.has(n.name))
        push('warn', tpl('Node "{node}" cannot be reached from the entry "{entry}": it is never entered at runtime (check whether a jump is missing)', {
          node: label, entry: entryNode.value || 'main',
        }), n.name);

      if (n.kind === 1) {
        if ((n.collect_http_url || '').length > MAX_URL_LEN)
          push('error', tpl('The HTTP URL of collect node "{node}" exceeds the URL length limit of {max} characters (the core truncates it → the request goes to a wrong address)', {
            node: label, max: MAX_URL_LEN,
          }), n.name);
        if ((n.collect_prefix || '').length > MAX_PREFIX_LEN)
          push('error', tpl('The transfer prefix of collect node "{node}" exceeds the prefix length limit of {max} characters (the core truncates it)', {
            node: label, max: MAX_PREFIX_LEN,
          }), n.name);
      }

      if (clipKnown) {
        const missing = new Set();
        const checkClip = (clip) => { if (clip && !clipKnown.has(clip)) missing.add(clip); };
        checkClip(n.prompt);
        ['collect_prompt', 'collect_http_prompt', 'collect_hangup_prompt', 'collect_fail_prompt']
          .forEach(k => checkClip(n[k]));
        for (const c of n.choices || []) if (c.act === 'play') checkClip(c.arg);
        if (n.timeout_action && n.timeout_action.act === 'play') checkClip(n.timeout_action.arg);
        if (n.invalid_action && n.invalid_action.act === 'play') checkClip(n.invalid_action.arg);
        if (missing.size)
          push('warn', tpl('Node "{node}" references prompts that are not in the prompt library: {clips} (not uploaded or the path is wrong; inbound calls fail to play and hang up)', {
            node: label, clips: [...missing].join(', '),
          }), n.name);
      }

      for (const [kind, a] of [[t('no-input timeout'), n.timeout_action], [t('invalid digit'), n.invalid_action]]) {
        if (a && a.act === 'transfer' && !a.arg)
          push('error', tpl('Node "{node}" has an empty transfer target for {kind}', { node: label, kind }), n.name);
        if (a && a.act === 'submenu' && !names.includes(a.arg || ''))
          push('error', tpl('Node "{node}" jumps to a nonexistent node "{target}" on {kind}', {
            node: label, target: a.arg || '', kind,
          }), n.name);
      }

      if (n.kind === 1) {
        if (Number(n.collect_max_digits) < Number(n.collect_min_digits))
          push('error', tpl('Collect node "{node}": the maximum digits is smaller than the minimum digits', { node: label }), n.name);
        if (!n.prompt)
          push('warn', tpl('Collect node "{node}" has no prompt (e.g. "please enter the extension")', { node: label }), n.name);
        if (n.collect_finish !== 0) {
          if (!n.collect_http_url)
            push('error', tpl('Collect node "{node}" has no HTTP URL', { node: label }), n.name);
          else if (!/^https?:\/\//i.test(n.collect_http_url))
            push('error', tpl('The HTTP URL of collect node "{node}" must start with http:// or https://', { node: label }), n.name);
        }
        if (n.collect_finish === 3) {
          if (!n.collect_next_node)
            push('error', tpl('Collect node "{node}" uses "enter a menu after an HTTP query" but no target node is set', { node: label }), n.name);
          else if (!names.includes(n.collect_next_node))
            push('error', tpl('Collect node "{node}" has a target node "{target}" that does not exist', {
              node: label, target: n.collect_next_node,
            }), n.name);
        }
        if (n.collect_fail_goto && !names.includes(n.collect_fail_goto))
          push('error', tpl('Collect node "{node}" has a transfer-failure node "{target}" that does not exist', {
            node: label, target: n.collect_fail_goto,
          }), n.name);
        return;
      }

      /* 按键菜单：无提示音的菜单等于“静音收键”，呼入方会一头雾水 */
      if ((n.choices || []).length && !n.prompt)
        push('warn', tpl('Node "{node}" has choices but no prompt (callers do not know what to press)', { node: label }), n.name);

      const keys = n.choices.map(c => c.key);
      const dup = keys.filter((k, i) => keys.indexOf(k) !== i);
      if (dup.length) {
        for (const k of new Set(dup))
          push('error', tpl('Node "{node}" has a duplicate choice {key} (the later one is ignored)', { node: label, key: k }), n.name, k);
      }
      n.choices.forEach(c => {
        if (c.act === 'submenu') {
          if (!c.arg) push('error', tpl('Node "{node}" choice {key} has no submenu', { node: label, key: c.key }), n.name, c.key);
          else if (!names.includes(c.arg))
            push('error', tpl('Node "{node}" choice {key} points to a nonexistent submenu "{target}"', {
              node: label, key: c.key, target: c.arg,
            }), n.name, c.key);
        }
        if (c.act === 'collect') {
          const target = list.find(x => x.name === c.arg);
          if (!c.arg || !target) push('error', tpl('Node "{node}" choice {key} has no collect node', { node: label, key: c.key }), n.name, c.key);
          else if (target.kind !== 1) push('error', tpl('Node "{node}" choice {key} points to "{target}", which is not a collect node', {
            node: label, key: c.key, target: c.arg,
          }), n.name, c.key);
        }
        if (c.act === 'transfer' && !c.arg)
          push('error', tpl('Node "{node}" choice {key} has no transfer target', { node: label, key: c.key }), n.name, c.key);
        if (c.act === 'play' && !c.arg)
          push('error', tpl('Node "{node}" choice {key} has no audio file', { node: label, key: c.key }), n.name, c.key);
        if (c.arg && c.arg === n.name && (c.act === 'submenu' || c.act === 'collect'))
          push('warn', tpl('Node "{node}" choice {key} points to itself (self loop, the call stays in this menu)', {
            node: label, key: c.key,
          }), n.name, c.key);
      });
    });

    const rows = buildRows(list, entryNode.value, new Set(), '');
    const maxDepth = rows.reduce((m, r) => Math.max(m, r.depth), 0);
    if (maxDepth >= 8) push('warn', tpl('The menu is already {n} levels deep, keep it within 5 levels so callers do not get lost', { n: maxDepth + 1 }));
    if (list.length > 120) push('warn', tpl('Node count {n} is close to the core limit of 128, the rest will not be loaded', { n: list.length }));
    return out;
  });

  const byNode = computed(() => {
    const m = new Map();
    for (const it of issues.value) {
      if (!it.name) continue;
      let e = m.get(it.name);
      if (!e) {
        e = { errors: 0, warns: 0, msg: [], keyErr: new Set(), keyWarn: new Set() };
        m.set(it.name, e);
      }
      e.msg.push(it);
      if (it.level === 'error') {
        e.errors++;
        if (it.key) e.keyErr.add(it.key);
      } else {
        e.warns++;
        if (it.key) e.keyWarn.add(it.key);
      }
    }
    return m;
  });

  const nodeIssues = (name) => (byNode.value.get(name) || { msg: [] }).msg;
  const nodeErrCount = (name) => (byNode.value.get(name) || { errors: 0 }).errors;
  const nodeWarnCount = (name) => (byNode.value.get(name) || { warns: 0 }).warns;
  /* 某个按键上的第一条问题（行内提示 + 行标红用） */
  function keyIssueOf(name, key) {
    const list = nodeIssues(name).filter(it => it.key === key);
    return list.find(it => it.level === 'error') || list.find(it => it.level === 'warn') || null;
  }

  const errors = computed(() => issues.value.filter(i => i.level === 'error'));
  const warns = computed(() => issues.value.filter(i => i.level === 'warn'));

  return { issues, byNode, errors, warns, promptList, nodeIssues, nodeErrCount, nodeWarnCount, keyIssueOf };
}
