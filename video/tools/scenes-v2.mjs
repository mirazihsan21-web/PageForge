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

export const SCENES = {
  // Hero: fill, squeeze, check.
  1: {
    async setup(h) { await h.tab('cache'); await stopCache(h); await h.page.evaluate(() => scrollTo(0, 0)); },
    async run(h) {
      await h.sleep(200);
      await h.click('#cacheStart', 500);
      await h.waitText('#cacheStatus', /Running|running/);
      await h.until('Here, a hundred thousand', -0.4);
      await h.click('#fillBtn');
      await h.until('and the available RAM', -0.3);
      await h.select('#simFree', '40', 500);
      await h.click('#simBtn', 500);
      await h.until('The cache compresses');
      await h.point('.cache-figs', 800, 0.35, 0.5);
      await h.until('No key is lost', -0.4);
      await h.click('#verifyBtn', 500);
      await h.sleep(700);
      await h.point('#toolOut', 700, 0.25, 0.5);
    },
    tail: 2,
    async teardown(h) { await stopCache(h); },
  },

  // How it works: live paging behind the diagram, then Windows' meter and the page map.
  2: {
    async setup(h) { await h.tab('live'); await longLive(h, 9_000_000); },
    async run(h) {
      await h.sleep(200);
      await h.click('#liveForm button[type=submit]', 500);
      await h.sleep(600);
      await h.point('#liveMap', 900, 0.4, 0.4);
      await h.until('The region is reserved', -0.3);
      await h.page.evaluate(() => { document.querySelector('details.tech').open = true; });
      await h.scrollTo('#lSys', 'center');
      await h.point('#lSys', 700, 0.3, 0.2);
      await h.until('When the frame budget', -0.4);
      await h.scrollTo('#tab-live .tab-head', 'start');
      await h.point('#liveMap', 800, 0.55, 0.5);
      await h.until("Windows' own accounting", -0.5);
      await h.point('#memChart', 800, 0.6, 0.5);
      await h.until('sixteen megabytes of data', 0.4);
      await h.point('#liveMap', 800, 0.6, 0.55);
    },
    async teardown(h) { await h.page.evaluate(() => document.querySelector('[data-stop="live"]').click()); },
  },

  // Threads: queue meters, then sabotage on and off.
  3: {
    async setup(h) {
      await h.tab('live');
      await h.page.evaluate(() => { document.querySelector('#liveForm details.more').open = true; });
      await h.page.selectOption('#liveForm select[name=compressors]', '2');
      await h.page.evaluate(() => { document.querySelector('#liveForm details.more').open = false; document.querySelector('details.tech').open = true; });
      await longLive(h, 12_000_000);
      await h.page.click('#liveForm button[type=submit]');
      await h.sleep(2500);
      await h.page.locator('#lQueueBar').evaluate((e) => e.closest('.panel').scrollIntoView({ block: 'center' }));
      await h.sleep(500);
    },
    async run(h) {
      await h.until('a bounded buffer', -0.4);
      await h.point('#lQueueBar', 800, 0.4, 0.5);
      await h.until('a pool of compressor threads', -0.2);
      await h.point('#lBusyBar', 700, 0.4, 0.5);
      await h.until('Write-protecting a page', -1.0);
      await h.page.evaluate(() => document.querySelector('[data-stop="live"]').click());
      await h.tab('sabotage');
      await h.click('#sabForm button[type=submit]', 500);
      await h.until('with it restored', -1.6);
      await h.click('[data-stop="sab"]', 220);
      await h.sleep(60);
      await h.click('#sabForm label.check', 220);
      await h.sleep(40);
      await h.click('#sabForm button[type=submit]', 220);
      await h.sleep(400);
      await h.point('#sabCount', 700);
    },
    tail: 2.5,
    async teardown(h) { await h.page.evaluate(() => document.querySelector('[data-stop="sab"]').click()); },
  },

  // Policy race, Belady, advisor (pre-run), loop order.
  4: {
    async setup(h) {
      await h.tab('bench');
      await h.page.click('[data-bench="grid"]');
      await shown(h, '#advisor');
      await h.page.waitForFunction(() => !document.querySelector('[data-bench]').disabled, null, { timeout: 120000 });
      await h.tab('belady');
      await h.page.click('#beladyRun');
      await h.page.waitForFunction(() => !document.querySelector('#beladyAll').disabled, null, { timeout: 60000 });
      await h.page.click('#beladyAll');
      await h.sleep(300);
      await h.tab('race');
    },
    async run(h) {
      await h.sleep(200);
      await h.click('#raceForm button[type=submit]', 500);
      await h.until('are compared on an identical', 0.4);
      await h.point('#raceMaps', 800, 0.5, 0.5);
      await h.until("Bell-ah-dee's anomaly", -1.3);
      await h.page.evaluate(() => document.querySelector('[data-stop="race"]').click());
      await h.click('.tabs button[data-tab="belady"]', 350);
      await h.point('#beladyOut', 700, 0.5, 0.3);
      await h.until('The advisor locates', -0.6);
      await h.tab('bench');
      await h.point('#adviceText', 700, 0.3, 0.5);
      await h.until('and a column-major', -0.6);
      await h.click('[data-bench="locality"]', 450);
      await h.sleep(1200);
      await h.page.evaluate(() => scrollTo({ top: 0, behavior: 'smooth' }));
    },
    tail: 2,
  },

  // Optimizer, part 1: the squeeze run (pre-run) and its result.
  '5a': {
    voice: 5, to: ['Measured individually', -0.15],
    async setup(h) {
      await h.tab('opt');
      await h.page.click('#optForm button[type=submit]');
      await h.sleep(1500);
      await shown(h, '#optResults', 180000);
      await h.page.waitForFunction(() => !document.querySelector('#optLadder').disabled, null, { timeout: 180000 });
      await h.page.locator('#optResults').evaluate((e) => e.scrollIntoView({ block: 'center' }));
      await h.sleep(400);
    },
    async run(h) {
      await h.sleep(200);
      await h.point('#optConclusion', 900, 0.3, 0.5);
      await h.until('preserves an identical checksum', -0.2);
      await h.point('#optTable', 700, 0.95, 0.8);
    },
  },
  // Optimizer, part 2: the ladder table, already measured.
  '5b': {
    voice: 5, from: ['Measured individually', -0.15], tail: 2,
    async setup(h) {
      await h.tab('opt');
      await h.page.click('#optLadder');
      await h.sleep(1500);
      await h.page.waitForFunction(() => !document.querySelector('#optLadder').disabled, null, { timeout: 180000, polling: 300 });
      await h.page.locator('#optLadderOut').evaluate((e) => e.scrollIntoView({ block: 'center' }));
      await h.sleep(500);
    },
    async run(h) {
      await h.point('#ladderTable tr:has-text("batch")', 700, 0.72, 0.5);
      await h.until('and prefetching', -0.2);
      await h.point('#ladderTable tr:has-text("refetch")', 700, 0.45, 0.5);
    },
  },

  // Speed: Redis commands in the console (the comparison chart is drawn over the rest).
  6: {
    async setup(h) {
      await h.tab('cache'); await stopCache(h); await h.page.evaluate(() => scrollTo(0, 0));
      await h.page.click('#cacheStart');
      await h.waitText('#cacheStatus', /Running|running/);
      await h.sleep(1500);
    },
    async run(h) {
      await h.sleep(200);
      await h.click('#cacheCli input[name=line]', 600);
      for (const cmd of ['SET user:1 "Alice"', 'GET user:1', 'PING']) {
        await h.page.keyboard.type(cmd, { delay: 45 });
        await h.page.keyboard.press('Enter');
        await h.sleep(350);
      }
    },
    async teardown(h) { await stopCache(h); },
  },
};

async function center(h, sel, dx = 0.5, dy = 0.5) {
  const b = await h.page.locator(sel).first().boundingBox();
  return [b.x + b.width * dx, b.y + b.height * dy];
}
