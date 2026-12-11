// 运行时表格数据指纹：提取每个表格的「列头 + 每行非空单元格文本」。
// 补的是前面所有维度的盲区：比标题/按钮/标签/类名，都比不出
// 「ui2 取错了后端字段名 ⇒ 单元格渲染成空/—」这种**数据级**缺口。
(() => {
  const norm = (s) => (s || '').replace(/\s+/g, ' ').trim();
  const isVolatile = (s) =>
    !s ||
    /^\d+$/.test(s) ||
    /^\d{4}[-/]\d{2}[-/]\d{2}/.test(s) ||
    /^\d{2}:\d{2}/.test(s) ||
    /^[0-9a-f]{8,}$/i.test(s) ||
    /^\d+(\.\d+)?(ms|s|%|KB|MB|GB)?$/.test(s) ||
    /^\d+[hms](\d+[hms])*$/.test(s);   // 时长倒计时 2h36m / 28m46s —— 每次采集都在变

  const tables = [];
  for (const tbl of document.querySelectorAll('table')) {
    const heads = [...tbl.querySelectorAll('thead th')].map((e) => norm(e.textContent)).filter(Boolean);
    const rows = [];
    for (const tr of tbl.querySelectorAll('tbody tr')) {
      const cells = [...tr.querySelectorAll('td')].map((e) => norm(e.textContent));
      // 行标识：用「非易变的单元格文本」集合当行签名（去掉空/占位）
      const sig = cells.filter((c) => c && c !== '—' && c !== '-' && !isVolatile(c)).sort();
      if (sig.length) rows.push(sig.join('|'));
    }
    tables.push({ heads, rows: [...new Set(rows)].sort() });
  }
  return JSON.stringify(tables);
})()
