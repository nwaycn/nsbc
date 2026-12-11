// 运行时表单默认值指纹：提取两版页面上每个可见表单控件的「当前值」。
// 补的是静态对账的已知盲区 —— 比 placeholder 比不出 input 的预填值、
// 比 t() 键比不出 select 默认选中项、比 props 比不出 checkbox 默认勾选。
(() => {
  const norm = (s) => (s || '').replace(/\s+/g, ' ').trim();
  // 明显易变的值：时间戳 / 日期 / 纯数字（分页 size 等由代码决定，另行单列）
  const isVolatile = (s) =>
    !s ||
    /^\d{4}[-/]\d{2}[-/]\d{2}/.test(s) ||
    /^\d{2}:\d{2}/.test(s) ||
    /^[0-9a-f]{8,}$/i.test(s) ||
    /^\d{4}-\d{2}-\d{2}T/.test(s);

  const rows = [];
  const seen = new Set();

  // 只看「用户能在当前页面上碰到」的控件：
  // 需要**逐级祖先**判定可见性 —— 只看元素自身的 display/visibility 不够，
  // 因为 el-dialog 关闭时内容仍在 DOM 里（v-show），内层 input 自身 display:block，
  // 会把「未打开的弹窗」误算成页面上的控件。
  const isRendered = (el) => {
    if (el.disabled) return false;
    for (let n = el; n && n !== document.body; n = n.parentElement) {
      const st = window.getComputedStyle(n);
      if (st.display === 'none' || st.visibility === 'hidden') return false;
    }
    const r = el.getBoundingClientRect();
    return r.width > 0 && r.height > 0;
  };

  const labelOf = (el) => {
    const ph = el.getAttribute('placeholder');
    if (ph) return 'ph:' + norm(ph);
    const name = el.getAttribute('name');
    if (name) return 'name:' + name;
    const id = el.getAttribute('id');
    if (id) return 'id:' + id;
    // 找最近的 label / form-item label
    const wrap = el.closest('.el-form-item');
    if (wrap) {
      const lb = wrap.querySelector('.el-form-item__label');
      if (lb) return 'lbl:' + norm(lb.textContent);
    }
    // 关联 label
    if (el.id) {
      const lb = document.querySelector('label[for="' + CSS.escape(el.id) + '"]');
      if (lb) return 'lbl:' + norm(lb.textContent);
    }
    const cls = (el.className && el.className.baseVal !== undefined)
      ? el.className.baseVal
      : (el.className || '');
    const key = String(cls).split(/\s+/).filter((c) => c.startsWith('el-')).slice(0, 2).join('.');
    return key ? 'cls:' + key : 'cls:' + el.tagName.toLowerCase();
  };

  for (const el of document.querySelectorAll('input, textarea, select')) {
    if (!isRendered(el)) continue;
    const tag = el.tagName.toLowerCase();
    const type = (el.getAttribute('type') || '').toLowerCase();
    const key = labelOf(el) + '|' + tag + '|' + type;
    if (seen.has(key)) continue;
    seen.add(key);

    let value = '';
    let extra = '';
    if (tag === 'select') {
      const sel = el.selectedOptions && el.selectedOptions[0];
      value = sel ? norm(sel.textContent) : '';
      extra = 'opts=' + el.options.length;
    } else if (type === 'checkbox' || type === 'radio') {
      value = el.checked ? '1' : '0';
      extra = el.checked ? 'checked' : 'unchecked';
    } else if (type === 'password') {
      value = el.value ? '***set***' : '***empty***';
    } else {
      value = norm(el.value);
    }
    if (isVolatile(value)) value = '';
    rows.push({
      k: key,
      v: value,
      x: extra,
      req: el.required ? 'req' : '',
      min: el.getAttribute('minlength') || el.getAttribute('min') || '',
      max: el.getAttribute('maxlength') || el.getAttribute('max') || '',
    });
  }
  rows.sort((a, b) => (a.k < b.k ? -1 : a.k > b.k ? 1 : 0));
  return JSON.stringify(rows);
})()
