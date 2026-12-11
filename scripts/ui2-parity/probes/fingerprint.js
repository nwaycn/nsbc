// 运行时能力指纹：在浏览器里提取一���真实渲染出来的"用户可见能力"。
// 与源码静态对账互补 —— 能抓到源码看不见的运行时差异（图标、渲染条件、实际文案）。
// 只提取稳定文本：过滤数字、时间戳、UUID 等易变值。
(() => {
  const norm = (s) => (s || '').replace(/\s+/g, ' ').trim();
  const isVolatile = (s) =>
    !s || /^\d+$/.test(s) ||
    /^\d{4}[-/]\d{2}[-/]\d{2}/.test(s) ||          // 日期
    /^\d{2}:\d{2}/.test(s) ||                       // 时间
    /^[0-9a-f]{8,}$/i.test(s) ||                    // hash/uuid
    /^\d+(\.\d+)?(ms|s|%|KB|MB|GB)?$/.test(s);      // 纯数值/单位
  const out = { headings: [], buttons: [], headers: [], labels: [], options: [], placeholders: [], links: [] };
  const push = (arr, v) => { v = norm(v); if (v && !isVolatile(v) && !arr.includes(v)) arr.push(v); };

  for (const el of document.querySelectorAll('h1,h2,h3,h4')) push(out.headings, el.textContent);
  for (const el of document.querySelectorAll('button,.el-button,button[type=submit]')) push(out.buttons, el.textContent);
  for (const el of document.querySelectorAll('th,.el-table__header th')) push(out.headers, el.textContent);
  for (const el of document.querySelectorAll('.el-form-item__label,label')) push(out.labels, el.textContent);
  for (const el of document.querySelectorAll('option,.el-select-dropdown__item')) push(out.options, el.textContent);
  for (const el of document.querySelectorAll('[placeholder]')) push(out.placeholders, el.getAttribute('placeholder'));
  for (const el of document.querySelectorAll('a[href],.el-link')) push(out.links, el.textContent);
  // 图标类名（fa-*）也是能力的一部分 —— 上轮就是靠它发现 FontAwesome 缺失
  const icons = [...new Set([...document.querySelectorAll('[class*="fa-"]')]
    .flatMap(e => [...e.classList].filter(c => /^fa[sbdl]?$/.test(c) || /^fa-/.test(c))))].sort();
  out.icons = icons;
  for (const k of Object.keys(out)) if (k !== 'icons') out[k].sort();
  return JSON.stringify(out);
})()
