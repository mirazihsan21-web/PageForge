// PageForge dashboard bridge. No npm packages needed.
//
//  GET  /                 static files from ../web
//  GET  /events           Server-Sent Events: every JSON line the engine prints
//  POST /api/run          {id, args:[...]} -> spawns pageforge.exe with args
//  POST /api/stop         {id?} -> stops one run (or all)
//  GET  /api/status       engine found? runs in progress?
//  GET  /api/recordings   list of recorded runs
//  GET  /recordings/<f>   a recorded run (.jsonl)
//  POST /api/tool         {id, tool, args} -> spawns pfcache / pfbench / pfhog
//  POST /api/cache/cmd    {port, line} -> sends one command to pfcache, returns the reply as text
//
// Listens on 127.0.0.1 only.
'use strict';
const http = require('http');
const fs = require('fs');
const path = require('path');
const { spawn } = require('child_process');
const readline = require('readline');

const PORT = Number(process.env.PORT || 7323);
const ROOT = path.resolve(__dirname, '..');
const WEB = path.join(ROOT, 'web');
const REC = path.join(ROOT, 'recordings');
const BUILD = process.env.PAGEFORGE_BIN || path.join(ROOT, 'engine', 'build');
const ENGINE = process.env.PAGEFORGE_EXE || path.join(BUILD, 'pageforge.exe');
const TOOLS = { pfcache: 'pfcache.exe', pfbench: 'pfbench.exe', pfhog: 'pfhog.exe' };
const net = require('net');
const os = require('os');

fs.mkdirSync(REC, { recursive: true });

const clients = new Set();
const runs = new Map(); // id -> { child, rec }

function broadcast(obj) {
  const msg = `data: ${JSON.stringify(obj)}\n\n`;
  for (const res of clients) res.write(msg);
}

const ALLOWED_CMDS = new Set(['run', 'belady', 'bench', 'trace', 'db']);

function startRun(id, args, record, tool) {
  const exe = tool ? TOOLS[tool] && path.join(BUILD, TOOLS[tool]) : ENGINE;
  if (!exe) throw new Error('unknown tool');
  if (!Array.isArray(args) || (!tool && !ALLOWED_CMDS.has(args[0]))) throw new Error('unknown command');
  if (!args.every((a) => typeof a === 'string' && /^[\w.,:-]*$/.test(a))) throw new Error('bad argument');
  if (!fs.existsSync(exe)) throw new Error(`${path.basename(exe)} not found - build it with .\\build.ps1`);
  stopRun(id);
  const child = spawn(exe, args, { windowsHide: true });
  let rec = null;
  if (record) {
    const stamp = new Date().toISOString().replace(/[:.]/g, '-').slice(0, 19);
    const name = `${stamp}_${String(record).replace(/[^\w-]/g, '')}.jsonl`;
    rec = fs.createWriteStream(path.join(REC, name));
  }
  runs.set(id, { child, rec, args });
  broadcast({ run: id, line: { type: 'spawned', args } });
  readline.createInterface({ input: child.stdout }).on('line', (l) => {
    if (!l.startsWith('{')) return;
    if (rec) rec.write(l + '\n');
    try {
      broadcast({ run: id, line: JSON.parse(l) });
    } catch {
      /* ignore partial lines */
    }
  });
  let errText = '';
  child.stderr.on('data', (d) => (errText += d.toString()));
  child.on('error', (e) => broadcast({ run: id, line: { type: 'error', message: e.message } }));
  child.on('close', (code) => {
    if (rec) rec.end();
    if (runs.get(id)?.child === child) runs.delete(id);
    broadcast({ run: id, line: { type: 'exit', code, stderr: errText.slice(-2000) } });
  });
}

function stopRun(id) {
  const ids = id ? [id] : [...runs.keys()];
  for (const k of ids) {
    const r = runs.get(k);
    if (r) {
      r.child.kill();
      runs.delete(k);
    }
  }
}

const MIME = { '.html': 'text/html', '.css': 'text/css', '.js': 'text/javascript', '.json': 'application/json',
  '.jsonl': 'application/x-ndjson', '.svg': 'image/svg+xml', '.png': 'image/png' };

function serveFile(res, base, rel) {
  const file = path.normalize(path.join(base, rel));
  if (!file.startsWith(base)) return send(res, 403, 'forbidden');
  fs.readFile(file, (err, data) => {
    if (err) return send(res, 404, 'not found');
    res.writeHead(200, { 'Content-Type': MIME[path.extname(file)] || 'application/octet-stream', 'Cache-Control': 'no-cache' });
    res.end(data);
  });
}

function send(res, code, body) {
  res.writeHead(code, { 'Content-Type': typeof body === 'string' ? 'text/plain' : 'application/json' });
  res.end(typeof body === 'string' ? body : JSON.stringify(body));
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    let s = '';
    req.on('data', (c) => {
      s += c;
      if (s.length > 1e5) reject(new Error('too large'));
    });
    req.on('end', () => {
      try {
        resolve(s ? JSON.parse(s) : {});
      } catch (e) {
        reject(e);
      }
    });
  });
}

// ---- talk to pfcache (redis-cli style) ----
function encodeCmd(line) {
  // split like redis-cli: spaces separate, "double" or 'single' quotes group
  const args = [];
  const re = /"((?:\\.|[^"\\])*)"|'([^']*)'|(\S+)/g;
  let m;
  while ((m = re.exec(line))) args.push(m[1] != null ? m[1].replace(/\\(.)/g, (_, c) => ({ n: '\n', r: '\r', t: '\t' })[c] || c) : m[2] != null ? m[2] : m[3]);
  if (!args.length) throw new Error('empty command');
  return '*' + args.length + '\r\n' + args.map((a) => '$' + Buffer.byteLength(a) + '\r\n' + a + '\r\n').join('');
}
// Parses one RESP reply from buf at pos; returns [text, newPos] or null if incomplete.
function parseReply(buf, pos, indent = '') {
  const eol = buf.indexOf('\r\n', pos);
  if (eol < 0) return null;
  const t = String.fromCharCode(buf[pos]);
  const rest = buf.toString('utf8', pos + 1, eol);
  let p = eol + 2;
  if (t === '+') return [rest, p];
  if (t === '-') return ['(error) ' + rest, p];
  if (t === ':') return ['(integer) ' + rest, p];
  if (t === '$') {
    const n = Number(rest);
    if (n < 0) return ['(nil)', p];
    if (buf.length < p + n + 2) return null;
    const s = buf.toString('utf8', p, p + n);
    return [s.includes('\r\n') ? s.replace(/\r\n/g, '\n') : JSON.stringify(s.length > 2000 ? s.slice(0, 2000) + '…' : s), p + n + 2];
  }
  if (t === '*') {
    const n = Number(rest);
    if (n < 0) return ['(nil)', p];
    if (n === 0) return ['(empty array)', p];
    const out = [];
    for (let i = 0; i < n; i++) {
      const r = parseReply(buf, p, indent + '   ');
      if (!r) return null;
      if (i < 200) out.push(`${indent}${i + 1}) ${r[0]}`);
      p = r[1];
    }
    if (n > 200) out.push(`${indent}… ${n - 200} more`);
    return [out.join('\n'), p];
  }
  throw new Error('bad reply');
}
function cacheCmd(port, line) {
  return new Promise((resolve, reject) => {
    const sock = net.connect({ host: '127.0.0.1', port }, () => sock.write(encodeCmd(line)));
    let buf = Buffer.alloc(0);
    const timer = setTimeout(() => { sock.destroy(); reject(new Error('no reply within 10 s')); }, 10000);
    sock.on('data', (d) => {
      buf = Buffer.concat([buf, d]);
      try {
        const r = parseReply(buf, 0);
        if (r) { clearTimeout(timer); sock.end(); resolve(r[0]); }
      } catch (e) { clearTimeout(timer); sock.destroy(); reject(e); }
    });
    sock.on('error', (e) => { clearTimeout(timer); reject(new Error(e.code === 'ECONNREFUSED' ? 'the cache is not running' : e.message)); });
  });
}

// Only this dashboard may use the API. The server listens on 127.0.0.1, but a
// web page in the user's browser could still POST to it (CSRF) or reach it
// through DNS rebinding, and the API can start programs and send commands to
// the cache. So: the Host must be ours, a browser Origin (if sent) must be
// ours, and POST bodies must be JSON (a cross-site page cannot send JSON
// without a CORS preflight, which this server never approves).
const OK_HOSTS = new Set([`localhost:${PORT}`, `127.0.0.1:${PORT}`]);
function trusted(req) {
  if (!OK_HOSTS.has(String(req.headers.host || '').toLowerCase())) return false;
  const origin = req.headers.origin;
  if (origin && !OK_HOSTS.has(origin.replace(/^http:\/\//, '').toLowerCase())) return false;
  if (req.method === 'POST' && !String(req.headers['content-type'] || '').startsWith('application/json')) return false;
  return true;
}

const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, 'http://localhost');
  if (!trusted(req)) return send(res, 403, 'forbidden');
  try {
    if (url.pathname === '/events') {
      res.writeHead(200, { 'Content-Type': 'text/event-stream', 'Cache-Control': 'no-cache', Connection: 'keep-alive' });
      res.write(': connected\n\n');
      clients.add(res);
      req.on('close', () => clients.delete(res));
      return;
    }
    if (url.pathname === '/api/status') {
      return send(res, 200, { engine: fs.existsSync(ENGINE), cache: fs.existsSync(path.join(BUILD, TOOLS.pfcache)),
        runs: [...runs.keys()], runArgs: Object.fromEntries([...runs].map(([k, r]) => [k, r.args])), totalRam: os.totalmem(), freeRam: os.freemem() });
    }
    if (url.pathname === '/api/run' && req.method === 'POST') {
      const b = await readBody(req);
      startRun(String(b.id || 'main'), b.args, b.record);
      return send(res, 200, { ok: true });
    }
    if (url.pathname === '/api/tool' && req.method === 'POST') {
      const b = await readBody(req);
      startRun(String(b.id || b.tool), b.args, null, String(b.tool));
      return send(res, 200, { ok: true });
    }
    if (url.pathname === '/api/cache/cmd' && req.method === 'POST') {
      const b = await readBody(req);
      const port = Number(b.port) || 6379;
      const line = String(b.line || '').slice(0, 8192);
      try {
        return send(res, 200, { reply: await cacheCmd(port, line) });
      } catch (e) {
        return send(res, 200, { error: e.message });
      }
    }
    if (url.pathname === '/api/stop' && req.method === 'POST') {
      const b = await readBody(req);
      stopRun(b.id ? String(b.id) : null);
      return send(res, 200, { ok: true });
    }
    if (url.pathname === '/api/recordings') {
      const files = fs.readdirSync(REC).filter((f) => f.endsWith('.jsonl')).sort().reverse();
      return send(res, 200, files);
    }
    if (url.pathname.startsWith('/recordings/')) {
      return serveFile(res, REC, decodeURIComponent(url.pathname.slice('/recordings/'.length)));
    }
    return serveFile(res, WEB, url.pathname === '/' ? 'index.html' : decodeURIComponent(url.pathname));
  } catch (e) {
    return send(res, 400, { error: e.message });
  }
});

server.listen(PORT, '127.0.0.1', () => {
  console.log(`PageForge dashboard: http://localhost:${PORT}`);
  if (!fs.existsSync(ENGINE)) console.log(`(engine not found at ${ENGINE} - build it with .\\build.ps1; replay still works)`);
});
process.on('exit', () => stopRun(null));
process.on('SIGINT', () => process.exit(0));
