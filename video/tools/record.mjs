// Records one scene of real dashboard footage, timed to its voice clip.
// Usage: node tools/record.mjs <scene> [--keep-frames]
// Needs the dashboard running at http://localhost:7323 (node server/server.js).
import { chromium } from 'playwright-core';
import { execFileSync } from 'node:child_process';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
// PF_V=v2 records version 2: voice from public/voice-v2, scenes-v2.mjs, clips to public/clips-v2
const V = process.env.PF_V ? '-' + process.env.PF_V : '';
const { SCENES } = await import(`./scenes${V}.mjs`);

const ROOT = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const CHROME = 'C:/Program Files/Google/Chrome/Application/chrome.exe';
const URL = 'http://localhost:7323/?v=rec';
const W = 1920, H = 1080, FPS = 30;

const key = process.argv[2];
const scene = SCENES[key];
const n = scene?.voice ?? Number(key);
if (!scene) throw new Error('no scene ' + process.argv[2]);

// ---- voice timing: when does a phrase start in this scene's clip?
const voice = JSON.parse(fs.readFileSync(path.join(ROOT, `public/voice${V}`, `scene${n}.json`), 'utf8'));
const chars = voice.alignment.characters.join('');
const starts = voice.alignment.character_start_times_seconds;
const voiceEnd = voice.alignment.character_end_times_seconds.at(-1);
function rawAt(phrase) {
  const i = chars.indexOf(phrase);
  if (i < 0) throw new Error(`phrase not in scene ${n}: ${phrase}`);
  return starts[i];
}
// A scene may cover only part of its voice clip: from/to are [phrase, offset] or seconds.
const when = (v) => (Array.isArray(v) ? rawAt(v[0]) + (v[1] ?? 0) : v);
const FROM = scene.from ? when(scene.from) : 0;
const TO = scene.to ? when(scene.to) : voiceEnd + (scene.tail ?? 1.5);
const at = (phrase) => rawAt(phrase) - FROM;

// ---- fake mouse cursor (headless Chrome draws none)
const CURSOR = `
addEventListener('DOMContentLoaded', () => {
  const c = document.createElement('div');
  c.id = '__cursor';
  c.innerHTML = '<svg width="26" height="26" viewBox="0 0 24 24"><path d="M4 2 L4 19 L8.5 14.8 L11.6 21.5 L14.4 20.3 L11.3 13.7 L17.5 13.7 Z" fill="#1B1B1B" stroke="#FFF" stroke-width="1.4" stroke-linejoin="round"/></svg>';
  Object.assign(c.style, { position: 'fixed', left: '0', top: '0', zIndex: 2147483647, pointerEvents: 'none',
    transform: 'translate(960px, 700px)', filter: 'drop-shadow(0 1px 2px rgba(0,0,0,.35))' });
  document.body.appendChild(c);
  addEventListener('mousemove', (e) => { c.style.transform = 'translate(' + (e.clientX - 3) + 'px,' + (e.clientY - 2) + 'px)'; }, true);
  addEventListener('mousedown', (e) => {
    const r = document.createElement('div');
    Object.assign(r.style, { position: 'fixed', left: (e.clientX - 18) + 'px', top: (e.clientY - 18) + 'px', width: '36px', height: '36px',
      borderRadius: '50%', border: '3px solid #0F6CBD', zIndex: 2147483646, pointerEvents: 'none', transition: 'transform .45s, opacity .45s' });
    document.body.appendChild(r);
    requestAnimationFrame(() => { r.style.transform = 'scale(1.8)'; r.style.opacity = '0'; });
    setTimeout(() => r.remove(), 600);
  }, true);
});
localStorage.setItem('pf-welcomed', '1');
`;

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// Real time -> video time. A warp plays everything after it faster (rate 2 = 2x).
const warps = []; // { real (s since t0), rate }
function vt(real) {
  let v = 0, last = 0, rate = 1;
  for (const w of warps) { if (real <= w.real) break; v += (w.real - last) * rate; last = w.real; rate = w.rate; }
  return v + (real - last) * rate;
}

async function main() {
  const browser = await chromium.launch({ executablePath: CHROME, headless: true, args: ['--hide-scrollbars'] });
  const ctx = await browser.newContext({ viewport: { width: W / 1.25, height: H / 1.25 }, deviceScaleFactor: 1.25 });
  await ctx.addInitScript(CURSOR);
  const page = await ctx.newPage();
  page.on('pageerror', (e) => console.error('page error:', e.message));
  page.on('dialog', (d) => d.dismiss());
  await page.goto(URL);
  await page.waitForSelector('#__cursor', { state: 'attached' });

  let mx = 960, my = 700;
  const h = {
    page, at, sleep,
    async tab(name) { await h.click(`.tabs button[data-tab="${name}"]`); await sleep(300); },
    async glide(x, y, ms = 700) {
      const sx = mx, sy = my, steps = Math.max(8, Math.round(ms / 16));
      for (let i = 1; i <= steps; i++) {
        const t = i / steps, e = t < 0.5 ? 2 * t * t : 1 - (-2 * t + 2) ** 2 / 2;
        await page.mouse.move(sx + (x - sx) * e, sy + (y - sy) * e);
        await sleep(ms / steps);
      }
      mx = x; my = y;
    },
    async point(sel, ms = 700, dx = 0.5, dy = 0.5) {
      const loc = page.locator(sel).first();
      await loc.scrollIntoViewIfNeeded();
      const b = await loc.boundingBox();
      if (!b) throw new Error('not visible: ' + sel);
      await h.glide(b.x + b.width * dx, b.y + b.height * dy, ms);
    },
    async click(sel, ms = 600) {
      await h.point(sel, ms);
      await sleep(120);
      await page.mouse.down(); await sleep(60); await page.mouse.up();
    },
    async select(sel, value, ms = 600) { await h.point(sel, ms); await page.selectOption(sel, value); await sleep(150); },
    async scrollTo(sel, block = 'start') {
      await page.locator(sel).first().evaluate((e, b) => e.scrollIntoView({ behavior: 'smooth', block: b }), block);
      await sleep(900);
    },
    async waitText(sel, re, timeout = 120000) {
      await page.waitForFunction(([s, r]) => new RegExp(r).test(document.querySelector(s)?.textContent || ''), [sel, re.source ?? re], { timeout, polling: 200 });
    },
    // wait until the voice reaches `phrase` (plus offset seconds)
    async until(phrase, off = 0) {
      await h.untilVideo(at(phrase) + off, phrase);
    },
    async untilVideo(target, label = '') {
      const late = vt((Date.now() - t0) / 1000) - target;
      if (late > 0.4) console.warn(`late by ${late.toFixed(1)} s for "${label}"`);
      while (vt((Date.now() - t0) / 1000) < target) await sleep(15);
    },
    warp(rate) { warps.push({ real: (Date.now() - t0) / 1000, rate }); },
    vnow() { return vt((Date.now() - t0) / 1000); },
    async dummy() {
    },
  };

  if (scene.setup) await scene.setup(h);
  await page.mouse.move(mx, my);

  // ---- record with the CDP screencast
  const frameDir = path.join(ROOT, 'raw', `scene${key}${V}`);
  fs.rmSync(frameDir, { recursive: true, force: true });
  fs.mkdirSync(frameDir, { recursive: true });
  const cdp = await ctx.newCDPSession(page);
  const frames = [];
  let writing = Promise.resolve();
  cdp.on('Page.screencastFrame', (f) => {
    const name = `f${String(frames.length).padStart(5, '0')}.jpg`;
    frames.push({ name, ts: Date.now() / 1000 });
    const buf = Buffer.from(f.data, 'base64');
    writing = writing.then(() => fs.promises.writeFile(path.join(frameDir, name), buf));
    cdp.send('Page.screencastFrameAck', { sessionId: f.sessionId }).catch(() => {});
  });
  // nudge a repaint so the first frame arrives at once
  await cdp.send('Page.startScreencast', { format: 'jpeg', quality: 92, maxWidth: W, maxHeight: H, everyNthFrame: 1 });
  var t0 = Date.now();
  await page.mouse.move(mx + 1, my);

  await scene.run(h);
  await h.untilVideo(TO - FROM, 'end');
  const tEnd = Date.now() / 1000;
  await cdp.send('Page.stopScreencast');
  await writing;
  if (scene.teardown) await scene.teardown(h).catch((e) => console.warn('teardown:', e.message));
  await browser.close();

  // ---- frames -> constant-rate mp4: output frame k shows the newest frame captured by video time k/FPS
  const start = t0 / 1000;
  const vts = frames.map((f) => vt(Math.max(0, f.ts - start)));
  const total = Math.round(vt(tEnd - start) * FPS);
  const seqDir = path.join(frameDir, 'seq');
  fs.mkdirSync(seqDir, { recursive: true });
  let j = 0;
  for (let k = 0; k < total; k++) {
    while (j + 1 < frames.length && vts[j + 1] <= k / FPS) j++;
    fs.linkSync(path.join(frameDir, frames[j].name), path.join(seqDir, `${String(k).padStart(5, '0')}.jpg`));
  }
  const out = path.join(ROOT, 'public', `clips${V}`, `scene${key}.mp4`);
  fs.mkdirSync(path.dirname(out), { recursive: true });
  execFileSync('ffmpeg', ['-y', '-loglevel', 'error', '-framerate', String(FPS), '-i', '%05d.jpg',
    '-vf', `scale=${W}:${H}:flags=lanczos,format=yuv420p`, '-c:v', 'libx264', '-preset', 'slow', '-crf', '16', out], { cwd: seqDir });
  console.log(`scene ${key} (voice ${FROM.toFixed(1)}-${TO.toFixed(1)} s): ${frames.length} frames, ${vt(tEnd - start).toFixed(1)} s (voice ${voiceEnd.toFixed(1)} s) -> ${out}`);
  if (!process.argv.includes('--keep-frames')) fs.rmSync(frameDir, { recursive: true, force: true });
}

main().catch((e) => { console.error(e); process.exit(1); });
