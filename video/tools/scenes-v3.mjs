// What happens on screen in each scene, timed to phrases in the voice clip.
// h.until('phrase') waits until Daniel starts saying that phrase.

async function stopCache(h) {
  await h.page.evaluate(async () => {
    const st = document.querySelector('#cacheStatus')?.textContent || '';
    if (!/Not running/i.test(st)) document.querySelector('#cacheStop').click();
  });
  await h.sleep(1500);
}
// make the next live run long enough to fill the scene
async function longLive(h, accesses) {
  await h.page.evaluate((n) => {
    const f = document.querySelector('#liveForm');
    let i = f.querySelector('input[name=accesses]');
    if (!i) { i = document.createElement('input'); i.type = 'hidden'; i.name = 'accesses'; f.append(i); }
    i.value = String(n);
  }, accesses);
}
const shown = (h, sel, timeout = 120000) =>
  h.page.waitForFunction((s) => { const e = document.querySelector(s); return e && !e.hidden; }, sel, { timeout, polling: 200 });

// Version 3 adds scene 7 (voice-v3/scene7). Scenes 1-6 reuse version 2's footage.
export const SCENES = {
  // Hashes in the console, then a 64 MB-limited cache filled with data that does not compress.
  '7a': {
    voice: 7, to: ['Under genuine pressure', -0.15],
    async setup(h) {
      await h.tab('cache'); await stopCache(h); await h.page.evaluate(() => scrollTo(0, 0));
      await h.page.selectOption('#cacheForm select[name=maxmemory]', '64mb');
      await h.page.click('#cacheStart');
      await h.waitText('#cacheStatus', /Running|running/);
      await h.page.selectOption('#fillKind', 'random');
      await h.sleep(1500);
    },
    async run(h) {
      await h.until('Hashes, transactions', -0.5);
      await h.click('#cacheCli input[name=line]', 500);
      for (const cmd of ['HSET user:2 name Bob city Dhaka', 'HGETALL user:2']) {
        await h.page.keyboard.type(cmd, { delay: 28 });
        await h.page.keyboard.press('Enter');
        await h.sleep(250);
      }
      await h.until('and a configured memory limit', -0.3);
      await h.click('#fillBtn', 450);
      await h.sleep(900);
      await h.point('.cache-figs', 600, 0.6, 0.5);
    },
    async teardown(h) { await stopCache(h); },
  },
  // Real pressure: pfhog takes most of the free RAM; the cache contracts.
  '7b': {
    voice: 7, from: ['Under genuine pressure', -0.15], to: ['Every run can be replayed', -0.15],
    async setup(h) {
      await h.tab('cache'); await stopCache(h); await h.page.evaluate(() => scrollTo(0, 0));
      await h.page.selectOption('#cacheForm select[name=maxmemory]', '');
      await h.page.click('#cacheStart');
      await h.waitText('#cacheStatus', /Running|running/);
      await h.page.selectOption('#fillKind', 'text');
      await h.page.click('#fillBtn');
      await h.sleep(4000);
      // pfhog takes several seconds to grab its RAM: start it before the clip, roll when it holds the RAM
      await h.page.click('#hogBtn');
      await h.waitText('#pressOut', /pfhog holds/, 60000);
      await h.sleep(300);
    },
    async run(h) {
      await h.point('#pressOut', 600, 0.3, 0.5);
      await h.until('it contracts', -0.3);
      await h.point('.cache-figs', 600, 0.35, 0.5);
    },
    async teardown(h) { await h.page.click('#cacheStop').catch(() => {}); await h.sleep(1500); },
  },
  // Replay a saved sabotage run, then the fault-latency benchmark.
  '7c': {
    voice: 7, from: ['Every run can be replayed', -0.15], tail: 1.5,
    async setup(h) {
      await h.tab('replay');
      await h.page.waitForSelector('#recordings button', { timeout: 20000 });
    },
    async run(h) {
      await h.point('#recordings', 500, 0.4, 0.15);
      await h.click('#recordings li:has-text("Sabotage on") button', 450);
      await h.until('and the lab measures', -0.3);
      await h.tab('bench');
      await h.click('[data-bench="latency"]', 450);
    },
  },
};

async function center(h, sel, dx = 0.5, dy = 0.5) {
  const b = await h.page.locator(sel).first().boundingBox();
  return [b.x + b.width * dx, b.y + b.height * dy];
}
