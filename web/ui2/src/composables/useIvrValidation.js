// IVR 校验：唯一错误源。issues 是扁平列表（底部兜底展示 + 保存阻断），
// byNode 按节点名聚合，供菜单树徽标 / 按键行内联 / 画布节点角标共用。
import { computed } from 'vue';
import { t } from '@/stores/i18n.js';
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
      push('error', t('Duplicate node names: ') + [...new Set(dupNames)].join(', '), dupNames[0]);
    if (list.some(n => !n.name))
      push('error', t('An unnamed node exists: the node name is the reference key for the entry and for jumps, it must be filled in'));
    if (!names.includes(entryNode.value))
      push('error', t('Entry node "') + (entryNode.value || 'main') + t('" does not exist, click a node star to set it again'));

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
        push('warn', t('Node ') + label + t(' has a parent menu "') + n.parent + t('" that does not exist, it is attached to the root level for now'), n.name);
      /* 核心侧字段长度：C 的 jstr 静默截断，超长会导致断链 / 放音失败 */
      if ((n.name || '').length > MAX_NAME_LEN)
        push('error', t('The node name "') + n.name.slice(0, 12) + t('…" exceeds ') + MAX_NAME_LEN + t(' characters (the core truncates it and jumps break)'), n.name);
      const longClips = [
        n.prompt, n.collect_prompt, n.collect_http_prompt, n.collect_hangup_prompt, n.collect_fail_prompt,
        ...(n.choices || []).filter(c => c.act === 'play').map(c => c.arg),
        n.timeout_action && n.timeout_action.act === 'play' ? n.timeout_action.arg : '',
        n.invalid_action && n.invalid_action.act === 'play' ? n.invalid_action.arg : '',
      ].filter(v => v && v.length > MAX_CLIP_LEN);
      if (longClips.length)
        push('error', t('The prompt path of node ') + label + t(' exceeds the prompt path length limit of ') + MAX_CLIP_LEN + t(' characters (the core truncates it → playback fails and the call hangs up)'), n.name);

      if (n.name && byName.size > 1 && !reachable.has(n.name))
        push('warn', t('Node ') + label + t(' cannot be reached from the entry "') + (entryNode.value || 'main') + t('": it is never entered at runtime (check whether a jump is missing)'), n.name);

      if (n.kind === 1) {
        if ((n.collect_http_url || '').length > MAX_URL_LEN)
          push('error', t('The HTTP URL of collect node ') + label + t(' exceeds the URL length limit of ') + MAX_URL_LEN + t(' characters (the core truncates it → the request goes to a wrong address)'), n.name);
        if ((n.collect_prefix || '').length > MAX_PREFIX_LEN)
          push('error', t('The transfer prefix of collect node ') + label + t(' exceeds the prefix length limit of ') + MAX_PREFIX_LEN + t(' characters (the core truncates it)'), n.name);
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
          push('warn', t('Node ') + label + t(' references prompts that are not in the prompt library: ') + [...missing].join(', ') + t(' (not uploaded or the path is wrong; inbound calls fail to play and hang up)'), n.name);
      }

      for (const [kind, a] of [[t('no-input timeout'), n.timeout_action], [t('invalid digit'), n.invalid_action]]) {
        if (a && a.act === 'transfer' && !a.arg)
          push('error', t('Node ') + label + t(' has an empty transfer target for ') + kind, n.name);
        if (a && a.act === 'submenu' && !names.includes(a.arg || ''))
          push('error', t('Node ') + label + t(' jumps to a nonexistent node "') + (a.arg || '') + t('" on ') + kind, n.name);
      }

      if (n.kind === 1) {
        if (Number(n.collect_max_digits) < Number(n.collect_min_digits))
          push('error', t('Collect node ') + label + t(': the maximum digits is smaller than the minimum digits'), n.name);
        if (!n.prompt)
          push('warn', t('Collect node ') + label + t(' has no prompt (e.g. "please enter the extension")'), n.name);
        if (n.collect_finish !== 0) {
          if (!n.collect_http_url)
            push('error', t('Collect node ') + label + t(' has no HTTP URL'), n.name);
          else if (!/^https?:\/\//i.test(n.collect_http_url))
            push('error', t('The HTTP URL of collect node ') + label + t(' must start with http:// or https://'), n.name);
        }
        if (n.collect_finish === 3) {
          if (!n.collect_next_node)
            push('error', t('Collect node ') + label + t(' uses "enter a menu after an HTTP query" but no target node is set'), n.name);
          else if (!names.includes(n.collect_next_node))
            push('error', t('Collect node ') + label + t(' has a target node "') + n.collect_next_node + t('" that does not exist'), n.name);
        }
        if (n.collect_fail_goto && !names.includes(n.collect_fail_goto))
          push('error', t('Collect node ') + label + t(' has a transfer-failure node "') + n.collect_fail_goto + t('" that does not exist'), n.name);
        return;
      }

      /* 按键菜单：无提示音的菜单等于“静音收键”，呼入方会一头雾水 */
      if ((n.choices || []).length && !n.prompt)
        push('warn', t('Node ') + label + t(' has choices but no prompt (callers do not know what to press)'), n.name);

      const keys = n.choices.map(c => c.key);
      const dup = keys.filter((k, i) => keys.indexOf(k) !== i);
      if (dup.length) {
        for (const k of new Set(dup))
          push('error', t('Node ') + label + t(' has a duplicate choice ') + k + t(' (the later one is ignored)'), n.name, k);
      }
      n.choices.forEach(c => {
        if (c.act === 'submenu') {
          if (!c.arg) push('error', t('Node ') + label + t(' choice ') + c.key + t(' has no submenu'), n.name, c.key);
          else if (!names.includes(c.arg))
            push('error', t('Node ') + label + t(' choice ') + c.key + t(' points to a nonexistent submenu "') + c.arg + t('"'), n.name, c.key);
        }
        if (c.act === 'collect') {
          const target = list.find(x => x.name === c.arg);
          if (!c.arg || !target) push('error', t('Node ') + label + t(' choice ') + c.key + t(' has no collect node'), n.name, c.key);
          else if (target.kind !== 1) push('error', t('Node ') + label + t(' choice ') + c.key + t(' points to "') + c.arg + t('", which is not a collect node'), n.name, c.key);
        }
        if (c.act === 'transfer' && !c.arg)
          push('error', t('Node ') + label + t(' choice ') + c.key + t(' has no transfer target'), n.name, c.key);
        if (c.act === 'play' && !c.arg)
          push('error', t('Node ') + label + t(' choice ') + c.key + t(' has no audio file'), n.name, c.key);
        if (c.arg && c.arg === n.name && (c.act === 'submenu' || c.act === 'collect'))
          push('warn', t('Node ') + label + t(' choice ') + c.key + t(' points to itself (self loop, the call stays in this menu)'), n.name, c.key);
      });
    });

    const rows = buildRows(list, entryNode.value, new Set(), '');
    const maxDepth = rows.reduce((m, r) => Math.max(m, r.depth), 0);
    if (maxDepth >= 8) push('warn', t('The menu is already ') + (maxDepth + 1) + t(' levels deep, keep it within 5 levels so callers do not get lost'));
    if (list.length > 120) push('warn', t('Node count ') + list.length + t(' is close to the core limit of 128, the rest will not be loaded'));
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
