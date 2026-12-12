// Render examples/demo/intro.html to PNG frames by stepping its renderAt(t).
//   node scripts/render-intro.mjs OUT_DIR [FPS] [only=t1,t2,...]
// Needs playwright-core and a Chromium; set PLAYWRIGHT_CORE and CHROMIUM if they
// are not found. Join the frames with:
//   ffmpeg -framerate 30 -i OUT_DIR/f%04d.png -c:v libx264 -pix_fmt yuv420p -crf 16 intro.mp4
import { createRequire } from 'node:module';
import { fileURLToPath, pathToFileURL } from 'node:url';
import path from 'node:path';
import fs from 'node:fs';
const require = createRequire(import.meta.url);
const { chromium } = require(process.env.PLAYWRIGHT_CORE || 'playwright-core');
const root = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const out = process.argv[2]; const fps = +(process.argv[3] || 30);
const only = (process.argv[4] || '').replace('only=', '').split(',').filter(Boolean).map(Number);
fs.mkdirSync(out, { recursive: true });
const browser = await chromium.launch({ executablePath: process.env.CHROMIUM || undefined });
const page = await browser.newPage({ viewport: { width: 1920, height: 1080 }, deviceScaleFactor: 1 });
await page.goto(pathToFileURL(path.join(root, 'examples/demo/intro.html')).href + '?raw');
const duration = await page.evaluate(() => window.DURATION);
const times = only.length ? only : Array.from({ length: Math.round(duration * fps) }, (_, i) => i / fps);
let n = 0;
for (const t of times) {
  await page.evaluate(t => window.renderAt(t), t);
  const name = only.length ? `t${t.toFixed(2)}.png` : `f${String(n).padStart(4, '0')}.png`;
  await page.screenshot({ path: path.join(out, name) }); n++;
}
await browser.close();
console.log(`${n} frames in ${out}`);
