const fs = require('fs');
const path = require('path');
const dir = __dirname;
const glassJs = fs.readFileSync(path.join(dir, 'liquid-glass/liquid-glass.js'), 'utf8');
const diamondJs = fs.readFileSync(path.join(dir, 'liquid-glass/liquid-diamond.js'), 'utf8');

const scene = `
<style>
  html,body{margin:0;height:100%;overflow:hidden;background:#080b14;color:#fff;
    font-family:"Segoe UI",system-ui,Arial,sans-serif}
  .scene{position:fixed;inset:0;
    background:
      radial-gradient(42vmax at 18% 28%, #ff4d6dcc, transparent 60%),
      radial-gradient(46vmax at 82% 76%, #2ee6a6cc, transparent 60%),
      radial-gradient(40vmax at 70% 18%, #4d7cffcc, transparent 60%),
      repeating-linear-gradient(0deg,#ffffff18 0 1px,transparent 1px 40px),
      repeating-linear-gradient(90deg,#ffffff18 0 1px,transparent 1px 40px),
      linear-gradient(135deg,#0d1730,#080b14);}
  .wrap{position:fixed;inset:0;display:flex;flex-direction:column;
    align-items:center;justify-content:center;gap:26px;pointer-events:none}
  .title{font-size:clamp(48px,9vw,120px);font-weight:850;letter-spacing:-4px;
    color:#ffffff; text-shadow:0 6px 40px #0008}
  .sub{font-size:clamp(16px,2vw,24px);color:#dfe6ff;max-width:820px;text-align:center;
    line-height:1.5;text-shadow:0 2px 18px #000a}
  .row{display:flex;gap:18px;flex-wrap:wrap;justify-content:center}
  .chip{font:600 18px/1 "Segoe UI",sans-serif;color:#fff;padding:16px 26px;border-radius:999px;
    border:1px solid #ffffff55;background:#ffffff14;backdrop-filter:blur(2px)}
  .band{position:fixed;left:0;right:0;height:120px;top:62%;pointer-events:none;
    background:repeating-linear-gradient(90deg,#0000 0 22px,#ffffff26 22px 44px);}
  .note{position:fixed;left:14px;bottom:12px;font:12px/1.4 ui-monospace,Consolas,monospace;
    color:#c9d2e6;background:#0009;padding:8px 12px;border-radius:8px;pointer-events:none;z-index:5}
</style>
<div class="scene"></div>
<div class="wrap">
  <div class="title">Liquid&nbsp;Glass</div>
  <div class="sub">Готовое решение shuding/liquid-glass, их собственные настройки. Тяни стекло мышью — фон под ним преломляется.</div>
  <div class="row">
    <div class="chip">Photos</div><div class="chip">Music</div>
    <div class="chip">Messages</div><div class="chip">Weather</div>
  </div>
</div>
<div class="band"></div>
<div class="note">shuding/liquid-glass — drag the glass</div>
`;

function page(title, js) {
  return `<!doctype html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>${title}</title></head><body>
${scene}
<script>
${js}
</script>
</body></html>`;
}

fs.writeFileSync(path.join(dir, 'shuding-glass.html'), page('shuding liquid-glass', glassJs));
fs.writeFileSync(path.join(dir, 'shuding-diamond.html'), page('shuding liquid-diamond', diamondJs));
console.log('wrote shuding-glass.html, shuding-diamond.html');
