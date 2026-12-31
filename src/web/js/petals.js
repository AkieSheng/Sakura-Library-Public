/* 樱花飘落：极轻量 canvas 粒子。性能控制：粒子少、上限帧率、页面隐藏时暂停、reduced-motion 直接关闭。 */
(function () {
  'use strict';

  const canvas = document.getElementById('petals');
  if (!canvas) return;

  const reduce = window.matchMedia('(prefers-reduced-motion: reduce)').matches;
  if (reduce) { canvas.style.display = 'none'; return; }

  const ctx = canvas.getContext('2d', { alpha: true });
  let width = 0, height = 0, dpr = 1;
  let petals = [];
  let running = true;
  let lastFrame = 0;
  const FRAME_INTERVAL = 1000 / 30; // 30fps 足够顺滑又省电

  function resize() {
    dpr = Math.min(window.devicePixelRatio || 1, 2);
    width = window.innerWidth;
    height = window.innerHeight;
    canvas.width = Math.floor(width * dpr);
    canvas.height = Math.floor(height * dpr);
    canvas.style.width = width + 'px';
    canvas.style.height = height + 'px';
    ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    seed();
  }

  function rand(a, b) { return a + Math.random() * (b - a); }

  function seed() {
    const area = width * height;
    const count = Math.max(10, Math.min(34, Math.round(area / 52000)));
    petals = Array.from({ length: count }, () => spawn(true));
  }

  function spawn(anywhere) {
    const size = rand(7, 15);
    return {
      x: rand(-40, width + 40),
      y: anywhere ? rand(-height * 0.2, height) : rand(-60, -10),
      size,
      speed: rand(0.25, 0.85),
      drift: rand(-0.35, 0.55),
      spin: rand(-0.02, 0.02),
      angle: rand(0, Math.PI * 2),
      hue: rand(330, 350),
      light: rand(78, 92),
      alpha: rand(0.35, 0.8),
      sway: rand(0.5, 1.4),
      phase: rand(0, Math.PI * 2),
    };
  }

  function drawPetal(p) {
    ctx.save();
    ctx.translate(p.x, p.y);
    ctx.rotate(p.angle);
    ctx.globalAlpha = p.alpha;
    ctx.fillStyle = `hsl(${p.hue} 92% ${p.light}%)`;
    // 花瓣形状：两段贝塞尔构成的可爱尖瓣
    const s = p.size;
    ctx.beginPath();
    ctx.moveTo(0, -s * 0.5);
    ctx.bezierCurveTo(s * 0.62, -s * 0.42, s * 0.5, s * 0.42, 0, s * 0.55);
    ctx.bezierCurveTo(-s * 0.5, s * 0.42, -s * 0.62, -s * 0.42, 0, -s * 0.5);
    ctx.fill();
    ctx.restore();
  }

  function frame(now) {
    if (!running) return;
    requestAnimationFrame(frame);
    if (now - lastFrame < FRAME_INTERVAL) return;
    lastFrame = now;

    ctx.clearRect(0, 0, width, height);
    for (let i = 0; i < petals.length; i++) {
      const p = petals[i];
      p.phase += 0.012;
      p.y += p.speed;
      p.x += p.drift + Math.sin(p.phase) * p.sway * 0.5;
      p.angle += p.spin;
      if (p.y > height + 30 || p.x < -80 || p.x > width + 80) petals[i] = spawn(false);
      drawPetal(p);
    }
  }

  document.addEventListener('visibilitychange', () => {
    running = !document.hidden;
    if (running) { lastFrame = 0; requestAnimationFrame(frame); }
  });

  let resizeTimer = null;
  window.addEventListener('resize', () => {
    clearTimeout(resizeTimer);
    resizeTimer = setTimeout(resize, 220);
  });

  resize();
  requestAnimationFrame(frame);
})();
