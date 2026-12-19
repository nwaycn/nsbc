// IVR 校验：唯一错误源。issues 是扁平列表（底部兜底展示 + 保存阻断），
// byNode 按节点名聚合，供菜单树徽标 / 按键行内联 / 画布节点角标共用。
import { computed } from 'vue';
import {
  DEFAULT_PROMPTS, buildRows, reachableFrom, MAX_NAME_LEN, MAX_CLIP_LEN, MAX_URL_LEN, MAX_PREFIX_LEN,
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
    return lib.length ? lib : DEFAULT_PROMPTS;
  });

  /* 每条 issue：{ level:'error'|'warn', msg, name, key? }。key 有值表示是某个按键上的问题 */
  const issues = computed(() => {
    const out = [];
    const push = (level, msg, name, key) => out.push({ level, msg, name: name || '', key: key || '' });
    const list = nodes.value || [];
    const names = list.map(n => n.name).filter(Boolean);
    const dupNames = names.filter((n, i) => names.indexOf(n) !== i);
    if (dupNames.length) push('error', '节点名重复：' + [...new Set(dupNames)].join(', '), dupNames[0]);
    if (list.some(n => !n.name)) push('error', '存在未命名节点：节点名是入口/跳转的引用键，必须填写');
    if (!names.includes(entryNode.value))
      push('error', `入口节点 "${entryNode.value || 'main'}" 不存在，请点节点星标重设`);

    /* 语音库已加载时才检查缺失语音，避免列表未拉取时误报 */
    const clipKnown = (prompts.value && prompts.value.length)
      ? new Set(promptList.value.map(p => p.value)) : null;

    /* 从入口 BFS：运行期只认跳转，parent 仅影响编排展示 ⇒ 不可达节点永远不会被呼入 */
    const byName = new Map();
    list.forEach(n => { if (n.name && !byName.has(n.name)) byName.set(n.name, n); });
    const reachable = reachableFrom(list, entryNode.value);

    list.forEach(n => {
      const label = n.name || '(未命名)';
      if (n.parent && !names.includes(n.parent))
        push('warn', `节点 ${label} 的上级菜单 "${n.parent}" 不存在，已临时挂到根层`, n.name);
      /* 核心侧字段长度：C 的 jstr 静默截断，超长会导致断链 / 放音失败 */
      if ((n.name || '').length > MAX_NAME_LEN)
        push('error', `节点名 "${n.name.slice(0, 12)}…" 超过 ${MAX_NAME_LEN} 字符（核心会截断，跳转将断链）`, n.name);
      const longClips = [
        n.prompt, n.collect_prompt, n.collect_http_prompt, n.collect_hangup_prompt, n.collect_fail_prompt,
        ...(n.choices || []).filter(c => c.act === 'play').map(c => c.arg),
        n.timeout_action && n.timeout_action.act === 'play' ? n.timeout_action.arg : '',
        n.invalid_action && n.invalid_action.act === 'play' ? n.invalid_action.arg : '',
      ].filter(v => v && v.length > MAX_CLIP_LEN);
      if (longClips.length)
        push('error', `节点 ${label} 的提示音路径超过 ${MAX_CLIP_LEN} 字符（核心会截断 → 放音失败直接挂机）`, n.name);

      if (n.name && byName.size > 1 && !reachable.has(n.name))
        push('warn', `节点 ${label} 无法从入口 "${entryNode.value || 'main'}" 到达：运行期永远不会进入（检查是否漏配跳转）`, n.name);

      if (n.kind === 1) {
        if ((n.collect_http_url || '').length > MAX_URL_LEN)
          push('error', `收号节点 ${label} 的 HTTP 地址超过 ${MAX_URL_LEN} 字符（核心会截断 → 请求到错误地址）`, n.name);
        if ((n.collect_prefix || '').length > MAX_PREFIX_LEN)
          push('error', `收号节点 ${label} 的转接前缀超过 ${MAX_PREFIX_LEN} 字符（核心会截断）`, n.name);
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
          push('warn', `节点 ${label} 引用的语音不在语音库：${[...missing].join('、')}（未上传或路径写错；呼入会放音失败直接挂机）`, n.name);
      }

      for (const [t, a] of [['无输入超时', n.timeout_action], ['无效按键', n.invalid_action]]) {
        if (a && a.act === 'transfer' && !a.arg)
          push('error', `节点 ${label} 的${t}转接目标为空`, n.name);
        if (a && a.act === 'submenu' && !names.includes(a.arg || ''))
          push('error', `节点 ${label} 的${t}跳转节点 "${a.arg || ''}" 不存在`, n.name);
      }

      if (n.kind === 1) {
        if (Number(n.collect_max_digits) < Number(n.collect_min_digits))
          push('error', `收号节点 ${label}：最多位数小于最少位数`, n.name);
        if (!n.prompt) push('warn', `收号节点 ${label} 未设置提示音（建议“请输入分机号”）`, n.name);
        if (n.collect_finish !== 0) {
          if (!n.collect_http_url) push('error', `收号节点 ${label} 未填写 HTTP 地址`, n.name);
          else if (!/^https?:\/\//i.test(n.collect_http_url))
            push('error', `收号节点 ${label} 的 HTTP 地址必须以 http:// 或 https:// 开头`, n.name);
        }
        if (n.collect_finish === 3) {
          if (!n.collect_next_node) push('error', `收号节点 ${label} 选择“HTTP 查询后进入菜单”但未指定目标节点`, n.name);
          else if (!names.includes(n.collect_next_node))
            push('error', `收号节点 ${label} 的目标节点 "${n.collect_next_node}" 不存在`, n.name);
        }
        if (n.collect_fail_goto && !names.includes(n.collect_fail_goto))
          push('error', `收号节点 ${label} 的转接失败跳转节点 "${n.collect_fail_goto}" 不存在`, n.name);
        return;
      }

      /* 按键菜单：无提示音的菜单等于“静音收键”，呼入方会一头雾水 */
      if ((n.choices || []).length && !n.prompt)
        push('warn', `节点 ${label} 有按键但没有提示音（呼入者不知道按什么）`, n.name);

      const keys = n.choices.map(c => c.key);
      const dup = keys.filter((k, i) => keys.indexOf(k) !== i);
      if (dup.length) {
        for (const k of new Set(dup))
          push('error', `节点 ${label} 按键 ${k} 重复（后面的会被忽略）`, n.name, k);
      }
      n.choices.forEach(c => {
        if (c.act === 'submenu') {
          if (!c.arg) push('error', `节点 ${label} 按键 ${c.key} 未指定子菜单`, n.name, c.key);
          else if (!names.includes(c.arg))
            push('error', `节点 ${label} 按键 ${c.key} 指向不存在的子菜单 "${c.arg}"`, n.name, c.key);
        }
        if (c.act === 'collect') {
          const t = list.find(x => x.name === c.arg);
          if (!c.arg || !t) push('error', `节点 ${label} 按键 ${c.key} 未指定收号节点`, n.name, c.key);
          else if (t.kind !== 1) push('error', `节点 ${label} 按键 ${c.key} 指向的 "${c.arg}" 不是收号节点`, n.name, c.key);
        }
        if (c.act === 'transfer' && !c.arg)
          push('error', `节点 ${label} 按键 ${c.key} 未填转接目标`, n.name, c.key);
        if (c.act === 'play' && !c.arg)
          push('error', `节点 ${label} 按键 ${c.key} 未选择放音文件`, n.name, c.key);
        if (c.arg && c.arg === n.name && (c.act === 'submenu' || c.act === 'collect'))
          push('warn', `节点 ${label} 按键 ${c.key} 指向自己（自环，通话会停留在此菜单）`, n.name, c.key);
      });
    });

    const rows = buildRows(list, entryNode.value, new Set(), '');
    const maxDepth = rows.reduce((m, r) => Math.max(m, r.depth), 0);
    if (maxDepth >= 8) push('warn', `菜单层级已达 ${maxDepth + 1} 层，建议控制在 5 层以内，避免用户迷路`);
    if (list.length > 120) push('warn', `节点数 ${list.length} 接近核心上限 128，超出部分不会加载`);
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
