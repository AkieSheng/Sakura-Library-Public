/* 主题必须在首屏绘制前定好，避免闪屏；外置为独立脚本以支持严格 CSP（禁止 inline script）。 */
(function () {
  try {
    var q = (location.search.match(/[?&]theme=(light|dark)/) || [])[1];
    var saved = localStorage.getItem('theme');
    var prefersDark = window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches;
    var theme = q || saved || (prefersDark ? 'dark' : 'light');
    document.documentElement.dataset.theme = theme;
    var meta = document.querySelector('meta[name="theme-color"]');
    if (meta) meta.setAttribute('content', theme === 'dark' ? '#241a24' : '#ffd9e8');
  } catch (e) {
    document.documentElement.dataset.theme = 'light';
  }
})();
