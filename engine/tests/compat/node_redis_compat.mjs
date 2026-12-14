// Compatibility test: the official Node.js client (node-redis) against pfcache.
//
//   npm install redis          (in any folder; set REDIS_MODULE to its path if not here)
//   node engine/tests/compat/node_redis_compat.mjs [port] [2|3]
import { createRequire } from 'module';

const require = createRequire(import.meta.url);
const { createClient } = require(process.env.REDIS_MODULE || 'redis');
const PORT = Number(process.argv[2] || 6379);
const RESP = Number(process.argv[3] || 2);
let failures = 0;

async function check(name, fn) {
  let ok = false, detail = '';
  try { ok = await fn(); } catch (e) { detail = `${e.name}: ${e.message}`; }
  console.log((ok ? '  ok    ' : '  FAIL  ') + name + (ok ? '' : '  ' + detail));
  if (!ok) failures++;
}
const raises = async (fn) => { try { await fn(); return false; } catch { return true; } };

const c = createClient({ url: `redis://127.0.0.1:${PORT}`, RESP });
c.on('error', (e) => console.log('client error:', e.message));
await c.connect();
console.log(`node-redis ${require(process.env.REDIS_MODULE ? process.env.REDIS_MODULE + '/package.json' : 'redis/package.json').version} against port ${PORT}, RESP${RESP}`);

await check('ping', async () => (await c.ping()) === 'PONG');
await check('flushDb', async () => (await c.flushDb()) === 'OK');
await check('set/get', async () => (await c.set('a', 'hello')) === 'OK' && (await c.get('a')) === 'hello');
await check('get missing is null', async () => (await c.get('missing')) === null);
await check('set EX / ttl', async () => (await c.set('e', '1', { EX: 100 })) === 'OK' && (await c.ttl('e')) >= 99);
await check('set NX', async () => (await c.set('a', 'x', { NX: true })) === null);
await check('incr/incrBy', async () => (await c.incr('n')) === 1 && (await c.incrBy('n', 9)) === 10);
await check('mSet/mGet', async () => (await c.mSet({ m1: '1', m2: '2' })) === 'OK' &&
  JSON.stringify(await c.mGet(['m1', 'm2', 'm3'])) === JSON.stringify(['1', '2', null]));
await check('del/exists', async () => (await c.del(['m1', 'm2'])) === 2 && (await c.exists('m1')) === 0);
await check('append/strLen', async () => (await c.append('a', ' world')) === 11 && (await c.strLen('a')) === 11);
await check('expire/persist', async () => (await c.expire('a', 50)) && (await c.persist('a')) && (await c.ttl('a')) === -1);
await check('Buffer values', async () => {
  const buf = Buffer.from([0, 1, 2, 255, 13, 10]);
  await c.set('bin', buf);
  const got = await c.withTypeMapping({ [3]: Buffer, [36]: Buffer }).get('bin');  // BLOB_STRING -> Buffer
  return Buffer.compare(Buffer.from(got), buf) === 0;
});
await check('scanIterator', async () => {
  await c.mSet(Object.fromEntries(Array.from({ length: 300 }, (_, i) => [`s:${i}`, String(i)])));
  const seen = new Set();
  for await (const keys of c.scanIterator({ MATCH: 's:*', COUNT: 40 })) for (const k of [].concat(keys)) seen.add(k);
  return seen.size === 300;
});
await check('info', async () => (await c.info('pageforge')).includes('pf_state'));
await check('configGet', async () => 'maxmemory' in (await c.configGet('maxmemory')));
await check('unknown command rejects', async () => raises(() => c.sendCommand(['LPUSH', 'l', 'x'])));
await check('auto-pipelining: 5000 parallel SETs', async () => {
  const r = await Promise.all(Array.from({ length: 5000 }, (_, i) => c.set(`p:${i}`, String(i))));
  return r.every((x) => x === 'OK') && (await c.get('p:4999')) === '4999';
});
await check('hSet/hGet/hGetAll', async () => (await c.hSet('h', { a: '1', b: '2' })) === 2 && (await c.hGet('h', 'a')) === '1' &&
  JSON.stringify(Object.entries(await c.hGetAll('h')).sort()) === JSON.stringify([['a', '1'], ['b', '2']]));
await check('hIncrBy/hLen/hDel', async () => (await c.hIncrBy('h', 'n', 7)) === 7 && (await c.hLen('h')) === 3 && (await c.hDel('h', ['a', 'b', 'n'])) === 3 && (await c.exists('h')) === 0);
await check('hash WRONGTYPE rejects', async () => { await c.hSet('h', 'x', '1'); return raises(() => c.get('h')); });
await check('multi/exec', async () => JSON.stringify(await c.multi().set('x', '1').incr('x').get('x').exec()) === JSON.stringify(['OK', 2, '2']));
await check('8 clients in parallel', async () => {
  const clients = await Promise.all(Array.from({ length: 8 }, () => createClient({ url: `redis://127.0.0.1:${PORT}`, RESP }).connect()));
  const bad = [];
  await Promise.all(clients.map(async (cl, n) => {
    for (let i = 0; i < 200; i++) {
      const k = `t:${n}:${i}`;
      await cl.set(k, k);
      if ((await cl.get(k)) !== k) bad.push(k);
    }
    await cl.quit();
  }));
  return bad.length === 0;
});

await c.quit();
console.log(failures ? `FAILED: ${failures}` : 'all passed');
process.exit(failures ? 1 : 0);
