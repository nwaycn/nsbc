// 统计/指标区数值指纹：抓主内容区 innerText 的「标签→数值」行。
// 前面所有维度都把纯数字当易变值过滤掉了 ⇒ 若 ui2 取错后端字段名，
// 统计卡会渲染成 0/— 而其它维度完全看不出来。这一维度专门补这个盲区。
(() => {
  const norm = (s) => (s || '').replace(/\s+/g, ' ').trim();
  const main = document.querySelector('main') || document.querySelector('.flex-1') || document.body;
  const lines = [];
  for (const el of main.querySelectorAll('*')) {
    // 只取「自身直接文本」节点（不含子元素的容器）
    const own = [...el.childNodes]
      .filter((n) => n.nodeType === 3)
      .map((n) => n.textContent)
      .join(' ')
      .replace(/\s+/g, ' ')
      .trim();
    if (!own) continue;
    // 叶子元素（无元素子节点）才取值，否则会把父容器整段文本重复抓进来
    if (el.children.length > 0) continue;
    if (own.length > 120) continue;
    lines.push(own);
  }
  return JSON.stringify([...new Set(lines)]);
})()
