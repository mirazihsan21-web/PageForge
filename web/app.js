// PageForge dashboard. Vanilla JS, no build step.
'use strict';

// ------------------------------------------------------------------ helpers
const $ = (s, el = document) => el.querySelector(s);
const $$ = (s, el = document) => [...el.querySelectorAll(s)];
const css = (v) => getComputedStyle(document.documentElement).getPropertyValue(v).trim();
const MB = 1024 * 1024;

function fmt(n, digits = 0) {
  if (n == null || !isFinite(n)) return '–';
  const a = Math.abs(n);
  if (a >= 1e6) return (n / 1e6).toFixed(a >= 1e7 ? 0 : 1) + 'M';
  if (a >= 1e4) return (n / 1e3).toFixed(a >= 1e5 ? 0 : 1) + 'k';
  return n.toLocaleString('en-US', { maximumFractionDigits: digits, minimumFractionDigits: 0 });
}
function fmtBytes(b) {
  if (b == null) return '–';
  if (b >= MB) return (b / MB).toFixed(1) + ' MB';
  if (b >= 1024) return (b / 1024).toFixed(0) + ' KB';
  return b + ' B';
}
const fmtUs = (u) => (u == null ? '–' : u < 0.1 ? '< 0.1 µs' : u < 10 ? u.toFixed(1) + ' µs' : Math.round(u) + ' µs');
const fmtMs = (m) => (m >= 1000 ? (m / 1000).toFixed(2) + ' s' : Math.round(m) + ' ms');
function el(tag, attrs = {}, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs)) {
    if (k === 'class') e.className = v;
    else if (k === 'style') e.style.cssText = v;
    else if (k === 'html') e.innerHTML = v;
    else e.setAttribute(k, v);
  }
  for (const k of kids) if (k != null) e.append(k);
  return e;
}

const STATES = {
  '.': { name: 'Not used yet', v: '--s-untouched' },
  R: { name: 'In RAM', v: '--s-resident' },
  r: { name: 'In RAM, not used lately', v: '--s-ref' },
  E: { name: 'Being moved out', v: '--s-evicting' },
  C: { name: 'Moved out, compressed', v: '--s-compressed' },
  Z: { name: 'Moved out, all zeros (free)', v: '--s-zero' },
  F: { name: 'Coming back in', v: '--s-faulting' },
};
const POLICY_COLOR = { fifo: '--c-fifo', clock: '--c-clock', random: '--c-random', opt: '--c-opt' };
const POLICY_NAME = { fifo: 'FIFO', clock: 'Clock', random: 'Random', opt: 'OPT' };

// ------------------------------------------------------------------ engine API
const api = {
  async run(id, args, record) {
    const r = await fetch('/api/run', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id, args, record }) });
    if (!r.ok) throw new Error((await r.json()).error || r.statusText);
  },
  stop(id) {
    return fetch('/api/stop', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id }) });
  },
};
const handlers = []; // [prefix, fn]
function on(prefix, fn) { handlers.push([prefix, fn]); }
function dispatch(run, line) {
  for (const [p, fn] of handlers) if (run === p || run.startsWith(p + '-')) fn(line, run);
}
function connect() {
  const es = new EventSource('/events');
  es.onmessage = (e) => {
    const m = JSON.parse(e.data);
    dispatch(m.run, m.line);
  };
}

// ------------------------------------------------------------------ page map
class PageMap {
  constructor(canvas, legend) {
    this.c = canvas;
    this.legend = legend;
    this.colors = {};
    for (const [ch, s] of Object.entries(STATES)) this.colors[ch] = css(s.v);
    this.corruptColor = css('--s-corrupt');
    this.states = '';
    new ResizeObserver(() => this.draw(this.states, this.hand, this.corrupt)).observe(canvas);
    canvas.addEventListener('mousemove', (e) => this.hover(e));
    canvas.addEventListener('mouseleave', () => tip.hide());
  }
  geometry() {
    const n = this.states.length || 1;
    const cols = Math.ceil(Math.sqrt(n));
    const rows = Math.ceil(n / cols);
    const w = this.c.clientWidth;
    const cell = w / cols;
    return { n, cols, rows, cell };
  }
  draw(states, hand = -1, corrupt = null) {
    this.states = states || '';
    this.hand = hand;
    this.corrupt = corrupt;
    const dpr = window.devicePixelRatio || 1;
    const w = this.c.clientWidth;
    if (!w) return;
    const { n, cols, rows, cell } = this.geometry();
    this.c.style.aspectRatio = `${cols} / ${rows}`;
    const h = cell * rows;
    if (this.c.width !== Math.round(w * dpr) || this.c.height !== Math.round(h * dpr)) {
      this.c.width = Math.round(w * dpr);
      this.c.height = Math.round(h * dpr);
    }
    const g = this.c.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, w, h);
    const gap = cell >= 6 ? 1 : 0.5;
    const counts = {};
    for (let i = 0; i < this.states.length; i++) {
      const ch = this.states[i];
      const bad = corrupt && corrupt.has(i);
      counts[bad ? '!' : ch] = (counts[bad ? '!' : ch] || 0) + 1;
      g.fillStyle = bad ? this.corruptColor : this.colors[ch] || '#333';
      g.fillRect((i % cols) * cell, Math.floor(i / cols) * cell, cell - gap, cell - gap);
    }
    if (hand >= 0 && hand < n) {
      const x = (hand % cols) * cell, y = Math.floor(hand / cols) * cell;
      g.strokeStyle = css('--ink');
      g.lineWidth = 2;
      g.strokeRect(x - 2, y - 2, cell + 3, cell + 3);
    }
    if (this.legend) this.renderLegend(counts);
  }
  renderLegend(counts) {
    const items = Object.entries(STATES).filter(([ch]) => ch !== 'F' || counts.F);
    const lis = items.map(([ch, s]) => `<li><i style="background:${this.colors[ch]}"></i>${s.name} <b>${fmt(counts[ch] || 0)}</b></li>`);
    if (this.corrupt) lis.push(`<li><i style="background:${this.corruptColor}"></i>Lost data <b>${fmt(counts['!'] || 0)}</b></li>`);
    lis.push('<li><i style="background:none;outline:2px solid var(--ink);outline-offset:-2px"></i>Clock hand (next page it checks)</li>');
    this.legend.innerHTML = lis.join('');
  }
  hover(e) {
    if (!this.states) return;
    const r = this.c.getBoundingClientRect();
    const { cols, cell } = this.geometry();
    const i = Math.floor((e.clientY - r.top) / cell) * cols + Math.floor((e.clientX - r.left) / cell);
    if (i < 0 || i >= this.states.length) return tip.hide();
    const bad = this.corrupt && this.corrupt.has(i);
    tip.show(e, `<b>Page ${i}</b><br>${STATES[this.states[i]]?.name || '?'}${bad ? '<br>Lost a write' : ''}${i === this.hand ? '<br>Under the Clock hand' : ''}`);
  }
}

// ------------------------------------------------------------------ tooltip
const tip = {
  node: null,
  show(e, html) {
    this.node ||= $('#tooltip');
    this.node.innerHTML = html;
    this.node.hidden = false;
    const x = Math.min(e.clientX + 14, window.innerWidth - this.node.offsetWidth - 8);
    const y = Math.min(e.clientY + 14, window.innerHeight - this.node.offsetHeight - 8);
    this.node.style.left = x + 'px';
    this.node.style.top = y + 'px';
  },
  hide() { if (this.node) this.node.hidden = true; },
};

// ------------------------------------------------------------------ line chart
class LineChart {
  constructor(host, { xFmt = (x) => x.toFixed(1) + ' s', yFmt = fmt, xLabel = '', yZero = true, xLog = false, pointTicks = true } = {}) {
    this.pointTicks = pointTicks;
    this.host = host;
    this.canvas = el('canvas');
    this.legend = el('div', { class: 'chart-legend' });
    host.append(this.canvas);
    host.after(this.legend);
    Object.assign(this, { xFmt, yFmt, xLabel, yZero, xLog });
    this.series = [];
    new ResizeObserver(() => this.render()).observe(host);
    this.canvas.addEventListener('mousemove', (e) => this.hover(e));
    this.canvas.addEventListener('mouseleave', () => { this.hx = null; tip.hide(); this.render(); });
  }
  set(series) {
    this.series = series;
    this.legend.innerHTML = series.length > 1
      ? series.map((s) => `<span><i class="${s.dash ? 'dash' : ''}" style="background:${s.color};color:${s.color}"></i>${s.name}</span>`).join('')
      : '';
    this.render();
  }
  bounds() {
    let x0 = Infinity, x1 = -Infinity, y0 = this.yZero ? 0 : Infinity, y1 = -Infinity;
    for (const s of this.series) for (const [x, y] of s.points) {
      x0 = Math.min(x0, x); x1 = Math.max(x1, x); y0 = Math.min(y0, y); y1 = Math.max(y1, y);
    }
    if (!isFinite(x0)) return null;
    if (x1 === x0) x1 = x0 + 1;
    if (y1 <= y0) y1 = y0 + 1;
    y1 *= 1.08;
    return { x0, x1, y0, y1 };
  }
  render() {
    const c = this.canvas, dpr = window.devicePixelRatio || 1;
    const w = this.host.clientWidth, h = this.host.clientHeight;
    if (!w || !h) return;
    c.width = w * dpr; c.height = h * dpr;
    const g = c.getContext('2d');
    g.setTransform(dpr, 0, 0, dpr, 0, 0);
    g.clearRect(0, 0, w, h);
    const b = this.bounds();
    const pad = { l: 52, r: 12, t: 8, b: 26 };
    this.pad = pad; this.b = b; this.w = w; this.h = h;
    g.font = '12px "Segoe UI Variable Text", "Segoe UI", sans-serif';
    g.fillStyle = css('--mute');
    if (!b) { g.fillText('Waiting for data…', pad.l, h / 2); return; }
    const X = (x) => this.xLog
      ? pad.l + (Math.log(x) - Math.log(b.x0)) / (Math.log(b.x1) - Math.log(b.x0) || 1) * (w - pad.l - pad.r)
      : pad.l + (x - b.x0) / (b.x1 - b.x0) * (w - pad.l - pad.r);
    const Y = (y) => h - pad.b - (y - b.y0) / (b.y1 - b.y0) * (h - pad.t - pad.b);
    this.X = X; this.Y = Y;
    // grid + y labels
    g.strokeStyle = css('--line'); g.lineWidth = 1;
    g.textAlign = 'right'; g.textBaseline = 'middle';
    for (let i = 0; i <= 4; i++) {
      const v = b.y0 + (b.y1 - b.y0) * i / 4;
      const y = Math.round(Y(v)) + .5;
      g.beginPath(); g.moveTo(pad.l, y); g.lineTo(w - pad.r, y); g.stroke();
      g.fillText(this.yFmt(v), pad.l - 6, y);
    }
    // x labels: use the x values of the first series if few, else 5 ticks
    g.textAlign = 'center'; g.textBaseline = 'top';
    const xs = this.series[0]?.points.map((p) => p[0]) || [];
    const ticks = this.pointTicks && xs.length && xs.length <= 9 ? xs : (w < 360 ? [0, 2, 4] : [0, 1, 2, 3, 4]).map((i) => b.x0 + (b.x1 - b.x0) * i / 4);
    for (const t of ticks) g.fillText(this.xFmt(t), X(t), h - pad.b + 6);
    // series
    for (const s of this.series) {
      if (!s.points.length) continue;
      g.strokeStyle = s.color; g.lineWidth = 2; g.lineJoin = 'round';
      g.setLineDash(s.dash ? [5, 4] : []);
      g.beginPath();
      s.points.forEach(([x, y], i) => (i ? g.lineTo(X(x), Y(y)) : g.moveTo(X(x), Y(y))));
      g.stroke();
      g.setLineDash([]);
      if (s.points.length <= 12) for (const [x, y] of s.points) {
        g.fillStyle = s.color; g.beginPath(); g.arc(X(x), Y(y), 4, 0, 7); g.fill();
        g.strokeStyle = css('--panel'); g.lineWidth = 2; g.stroke();
      }
    }
    if (this.hx != null) {
      g.strokeStyle = css('--ink-2'); g.lineWidth = 1;
      g.beginPath(); g.moveTo(X(this.hx) + .5, pad.t); g.lineTo(X(this.hx) + .5, h - pad.b); g.stroke();
    }
  }
  hover(e) {
    if (!this.b) return;
    const r = this.canvas.getBoundingClientRect();
    const mx = e.clientX - r.left;
    let best = null;
    for (const s of this.series) for (const p of s.points) {
      const d = Math.abs(this.X(p[0]) - mx);
      if (!best || d < best.d) best = { d, x: p[0] };
    }
    if (!best) return;
    this.hx = best.x;
    this.render();
    const rows = this.series.map((s) => {
      let q = null;
      for (const p of s.points) if (!q || Math.abs(p[0] - best.x) < Math.abs(q[0] - best.x)) q = p;
      return q ? `<span style="color:${s.color}">¦</span> ${s.name}: <b>${this.yFmt(q[1])}</b>` : '';
    });
    tip.show(e, `<b>${this.xLabel}${this.xFmt(best.x)}</b><br>${rows.join('<br>')}`);
  }
}

function hbars(host, rows, { fmtV = fmt, max } = {}) {
  const m = max ?? Math.max(...rows.map((r) => r.value), 1);
  host.innerHTML = '';
  host.classList.add('hbars');
  for (const r of rows) {
    const row = el('div', { class: 'hbar' },
      el('span', {}, r.label),
      el('div', { class: 'track' }, el('div', { class: 'fill', style: `width:${(r.value / m) * 100}%;background:${r.color || css('--ink-2')}` })),
      el('span', { class: 'num' }, fmtV(r.value)));
    if (r.sub) row.append(el('span', { class: 'sub' }, r.sub));
    host.append(row);
  }
}

// ------------------------------------------------------------------ tabs
function showTab(name) {
  for (const b of $$('.tabs button')) b.setAttribute('aria-selected', String(b.dataset.tab === name));
  for (const s of $$('.tab')) s.hidden = s.id !== 'tab-' + name;
  window.dispatchEvent(new Event('resize'));
  if (name === 'replay') loadRecordings();
}
$$('.tabs button').forEach((b) => b.addEventListener('click', () => showTab(b.dataset.tab)));

function formValues(form) {
  const o = {};
  for (const e of form.elements) {
    if (!e.name) continue;
    o[e.name] = e.type === 'checkbox' ? e.checked : e.value;
  }
  return o;
}
function bindRangeLabels(form, fmtFn) {
  for (const r of $$('input[type=range]', form)) {
    const lab = $(`.val[data-for="${r.name}"]`, form);
    const upd = () => (lab.innerHTML = fmtFn(r.name, +r.value));
    r.addEventListener('input', upd);
    upd();
  }
}
const framesLabel = (name, v) => (name === 'race' ? `<b>${v} µs</b>` : `<b>${(v * 4 / 1024).toFixed(v * 4 >= 10240 ? 0 : 1)} MB</b> (${v} pages)`);
$$('[data-stop]').forEach((b) => b.addEventListener('click', () => {
  const id = b.dataset.stop;
  if (id === 'race') ['race-fifo', 'race-clock', 'race-random'].forEach((r) => api.stop(r));
  else api.stop(id);
}));

// ================================================================== OPTIMIZER
const MODE_COLOR = { off: '--ink-2', auto: '--c-clock', fixed: '--c-fifo' };
const MODE_LONG = { off: 'Plain memory (for comparison)', auto: 'PageForge (automatic)', fixed: 'PageForge, fixed limit' };
const PHASE_NAME = { load: 'loading products', orders: 'taking orders', report: 'printing reports', restock: 'restocking', verify: 'checking the result', done: 'done' };
const opt = {
  map: new PageMap($('#optMap'), $('#optLegend')),
  chart: new LineChart($('#optChart'), { yFmt: (v) => v.toFixed(v < 10 ? 1 : 0) + ' MB', pointTicks: false }),
  reset(kind) {
    Object.assign(this, { kind, series: {}, free: [], over: {}, results: [], ladder: [], cur: null });
    this.redraw();
    $('#optEmpty').hidden = false;
    this.map.draw('');
  },
  redraw() {
    const s = Object.entries(this.series).map(([m, pts]) => ({ name: MODE_LONG[m], color: css(MODE_COLOR[m]), points: pts }));
    if (this.free.length) s.push({ name: 'RAM free for this program (top = plenty)', color: css('--c-budget'), dash: true, points: this.free });
    this.chart.set(s);
  },
  renderResults() {
    const rs = this.results;
    if (!rs.length) return;
    $('#optResults').hidden = false;
    const off = rs.find((r) => r.mode === 'off'), pf = rs.find((r) => r.mode === 'auto');
    const maxT = Math.max(...rs.map((r) => r.total_ms)), maxR = Math.max(...rs.map((r) => r.peak_ram));
    const bar = (v, m, c) => `<span class="cell-bar" style="width:${Math.max(2, (60 * v) / m)}px;background:${css(c)}"></span>`;
    // Plain memory always holds everything: its overshoot is exact. PageForge
    // needs a moment to compress after a squeeze: show how long it took.
    const offOver = (r) => Math.max(0, r.peak_ram - r.free_bytes);
    const fit = (r) => !r.free_bytes ? '<span class="delta">not limited</span>'
      : r.mode === 'off' ? (offOver(r) > 0 ? `<span class="bad">✗ needed ${fmtBytes(offOver(r))} more</span>` : '<span class="ok">✓ yes</span>')
      : r.settle_ms >= 0 ? `<span class="ok">✓ yes</span><span class="delta">${r.settle_ms < 20 ? 'at once' : 'after ' + fmtMs(r.settle_ms)}</span>`
      : '<span class="bad">✗ no</span>';
    const same = (r) => r.mode === 'off' ? '<span class="ok">reference</span>' : !off ? '' : r.checksum === off.checksum ? '<span class="ok">✓ same</span>' : '<span class="bad">✗ DIFFERENT</span>';
    $('#optTable').innerHTML = `<thead><tr><th>Run</th><th>Time</th><th>Average RAM</th><th>Peak RAM</th><th>Stayed within free RAM?</th><th>Pages brought back</th><th>Same answer?</th></tr></thead><tbody>` +
      rs.map((r) => `<tr><td class="mode" style="color:${css(MODE_COLOR[r.mode])}">${MODE_LONG[r.mode]}</td>
        <td>${bar(r.total_ms, maxT, MODE_COLOR[r.mode])}${fmtMs(r.total_ms)}</td>
        <td>${bar(r.avg_ram, maxR, MODE_COLOR[r.mode])}${fmtBytes(r.avg_ram)}</td>
        <td>${fmtBytes(r.peak_ram)}</td><td>${fit(r)}</td><td>${fmt(r.faults)}</td><td>${same(r)}</td></tr>`).join('') + '</tbody>';
    let c = '';
    if (pf && !pf.engaged) c = `There was enough free RAM, so PageForge did nothing: no compression, no page faults, ${fmtMs(pf.total_ms)}${off ? ` (plain memory: ${fmtMs(off.total_ms)})` : ''}.`;
    else if (pf) {
      const fitMsg = pf.settle_ms >= 0 ? `got under the ${fmtBytes(pf.free_bytes)} that was free ${pf.settle_ms < 20 ? 'at once' : `within ${fmtMs(pf.settle_ms)}`}` : `could not get under the ${fmtBytes(pf.free_bytes)} that was free`;
      c = `When RAM got tight, PageForge started compressing on its own and ${fitMsg}.`;
      if (off) c += offOver(off) > 0 ? ` Plain memory cannot shrink: it needed ${fmtBytes(offOver(off))} more than was free, so Windows would have had to push it to disk.` : ' Plain memory happened to fit as well.';
      if (off) c += ` Same answer: ${pf.checksum === off.checksum ? 'yes' : 'NO'}. The price: ${fmtMs(pf.total_ms)} instead of ${fmtMs(off.total_ms)}, because squeezed pages had to be brought back ${fmt(pf.faults)} times.`;
    }
    $('#optConclusion').textContent = c;
  },
  renderLadder() {
    const rs = this.ladder;
    if (!rs.length) return;
    $('#optLadderOut').hidden = false;
    const v1 = rs.find((r) => r.label === 'v1 pager');
    const off = rs.find((r) => r.mode === 'off');
    const pct = (a, b) => (b ? `${a <= b ? '-' : '+'}${Math.abs(Math.round(100 * (1 - a / b)))}%` : '');
    const cell = (v, base, f, r) => `${f(v)}${base && r !== v1 && r.mode !== 'off' ? `<span class="delta ${v < base ? 'good' : ''}">${pct(v, base)}</span>` : ''}`;
    $('#ladderTable').innerHTML = `<thead><tr><th>Step</th><th>Time</th><th>Page faults</th><th>System calls</th><th>Average RAM</th><th>Same answer?</th></tr></thead><tbody>` +
      rs.map((r) => `<tr><td class="mode">${r.label}</td><td>${cell(r.total_ms, v1?.total_ms, fmtMs, r)}</td><td>${cell(r.faults, v1?.faults, fmt, r)}</td>
        <td>${cell(r.syscalls, v1?.syscalls, fmt, r)}</td><td>${cell(r.avg_ram, v1?.avg_ram, fmtBytes, r)}</td>
        <td>${off ? (r.checksum === off.checksum ? '<span class="ok">✓ same</span>' : '<span class="bad">✗ DIFFERENT</span>') : ''}</td></tr>`).join('') + '</tbody>';
    const last = rs[rs.length - 1];
    $('#ladderConclusion').textContent = v1 && last.label.includes('auto') ?
      `From the first version of the pager to the tuned one: ${Math.round(100 * (1 - last.total_ms / v1.total_ms))}% less time, ${Math.round(100 * (1 - last.faults / v1.faults))}% fewer page faults, ${Math.round(100 * (1 - last.syscalls / v1.syscalls))}% fewer system calls and ${Math.round(100 * (1 - last.avg_ram / v1.avg_ram))}% less RAM, with the same answer every time. Percentages are against the v1 pager row.`
      : `Measuring step ${rs.length} of 6…`;
  },
  handle(line) {
    switch (line.type) {
      case 'db_start':
        opt.dataBytes = line.data_bytes;
        if (line.run === 'single') opt.cur = line.mode;
        break;
      case 'db_mode':
        opt.cur = line.mode;
        opt.free = [];
        $('#optProgress').textContent = `Running ${MODE_LONG[line.mode]}…`;
        break;
      case 'ram': {
        if (!opt.cur) break;
        const t = line.t / 1000;
        (opt.series[opt.cur] ||= []).push([t, line.ram / MB]);
        if (line.free) {
          // "Plenty" is drawn just above the top of the data so the chart keeps its scale.
          opt.free.push([t, Math.min(line.free, (opt.dataBytes || line.free) * 1.25) / MB]);
        }
        const state = opt.cur === 'auto' ? (line.compressing ? ' PageForge is compressing.' : ' PageForge is idle: enough RAM.') : '';
        $('#optPhase').textContent = `${MODE_LONG[opt.cur]}: ${PHASE_NAME[line.phase] || line.phase}… holding ${fmtBytes(line.ram)}${line.free ? ` of ${fmtBytes(line.free)} free` : ''}.${state}`;
        opt.redraw();
        break;
      }
      case 'tick':
        opt.map.draw(line.states, line.hand_page);
        $('#optEmpty').hidden = true;
        break;
      case 'db_result':
        opt.results.push(line);
        opt.renderResults();
        break;
      case 'ladder_row':
        opt.ladder.push(line);
        $('#optProgress').textContent = `Measured ${opt.ladder.length} of 6 versions…`;
        opt.renderLadder();
        break;
      case 'db_done':
        $('#optProgress').textContent = 'Done.';
        $('#optPhase').textContent = 'Each run: load → orders → reports → restock → verify.';
        break;
      case 'exit':
        $$('#optForm button').forEach((b) => (b.disabled = false));
        if (line.code) $('#optProgress').textContent = 'The program stopped early.';
        break;
      case 'error':
        $('#optProgress').textContent = 'Engine error: ' + line.message;
        break;
    }
  },
};
on('opt', opt.handle);
bindRangeLabels($('#optForm'), (n, v) => `<b>${v} MB</b>`);
function optRun(kind) {
  const v = formValues($('#optForm'));
  const common = ['--records', String(v.records), '--cold', String(v.cold), '--policy', v.policy, '--interval', '50'];
  const args = kind === 'ladder' ? ['db', '--ladder', '--ram', '16', ...common]
    : ['db', '--compare', '--free-mb', String(v.free), ...(v.squeeze ? ['--squeeze'] : []), ...common];
  opt.reset(kind);
  $('#optResults').hidden = true;
  $('#optLadderOut').hidden = kind !== 'ladder';
  if (kind === 'ladder') { $('#ladderTable').innerHTML = ''; $('#ladderConclusion').textContent = 'Running the same program 6 times, adding one optimization each time. This takes about 20 seconds…'; }
  $$('#optForm button:not([data-stop])').forEach((b) => (b.disabled = true));
  $('#optProgress').textContent = kind === 'ladder' ? 'Measured 0 of 6 versions…' : 'Running plain memory first, then PageForge…';
  return api.run('opt', args, null).catch((e) => { $('#optProgress').textContent = e.message; $$('#optForm button').forEach((b) => (b.disabled = false)); });
}
$('#optForm').addEventListener('submit', (e) => { e.preventDefault(); optRun('run'); });
$('#optLadder').addEventListener('click', () => optRun('ladder'));

// ================================================================== LIVE
const live = {
  map: new PageMap($('#liveMap'), $('#liveLegend')),
  mem: new LineChart($('#memChart'), { yFmt: (v) => v.toFixed(v < 10 ? 1 : 0) + ' MB' }),
  faults: new LineChart($('#faultChart'), { yFmt: fmt }),
  reset(start) {
    this.start = start;
    this.prev = null;
    this.pts = { touched: [], priv: [], budget: [], committed: [], major: [], minor: [] };
    this.baseline = null;
    $('#liveStatus').textContent = `Running: ${fmtBytes(start.pages * (start.page_size || 4096))} of data, ${fmtBytes(start.frames * (start.page_size || 4096))} of RAM allowed, ${POLICY_NAME[start.policy]} picks which page to move out.`;
  },
  tick(t) {
    if (!this.start) this.reset({ policy: 'clock', workload: '?', pages: t.states.length, frames: t.frames, threads: '?', compressors: '?', page_size: 4096 });
    const ps = this.start.page_size || 4096;
    this.map.draw(t.states, t.hand_page);
    $('#liveEmpty').hidden = true;
    const sec = t.t / 1000;
    let touched = 0;
    for (let i = 0; i < t.states.length; i++) if (t.states[i] !== '.') touched++;
    // Private bytes include the process baseline (code, heaps): subtract the
    // first sample so the line shows what paging adds.
    if (this.baseline == null) this.baseline = t.private_bytes - t.committed * ps - t.stored_bytes;
    this.pts.touched.push([sec, touched * ps / MB]);
    this.pts.priv.push([sec, Math.max(0, t.private_bytes - this.baseline) / MB]);
    this.pts.budget.push([sec, (t.frames * ps + t.stored_bytes) / MB]);
    $('#hUsed').textContent = fmtBytes(touched * ps);
    $('#hRam').textContent = fmtBytes(t.frames * ps);
    $('#hRatio').textContent = t.ratio ? t.ratio.toFixed(1) + ' times' : '–';
    if (this.prev && t.t > this.prev.t && t.accesses !== this.prev.accesses) {
      const dt = (t.t - this.prev.t) / 1000;
      const maj = (t.major - this.prev.major) / dt, min = (t.minor - this.prev.minor) / dt;
      $('#lMajor').textContent = fmt(maj);
      $('#lMinor').textContent = fmt(min);
      $('#hFaults').textContent = fmt(maj);
      this.pts.major.push([sec, maj]);
      this.pts.minor.push([sec, min]);
    }
    this.prev = t;
    $('#lP50').textContent = fmtUs(t.p50_us);
    $('#lP99').textContent = fmtUs(t.p99_us);
    $('#lRatio').textContent = t.ratio ? t.ratio.toFixed(2) + '×' : '–';
    $('#lStored').textContent = fmt(t.stored_pages);
    $('#lBytes').textContent = fmtBytes(t.stored_bytes);
    $('#lZero').textContent = fmt(t.zero_pages);
    $('#lQueue').textContent = `${t.queue}/${t.queue_cap}`;
    $('#lQueueBar').style.width = (t.queue_cap ? (100 * t.queue) / t.queue_cap : 0) + '%';
    const workers = +this.start.compressors || 0;
    $('#lBusy').textContent = workers ? `${t.busy}/${workers}` : '–';
    $('#lBusyBar').style.width = (workers ? (100 * t.busy) / workers : 0) + '%';
    $('#lDirect').textContent = fmt(t.direct);
    $('#lAsync').textContent = fmt(t.async);
    const sc = t.syscalls;
    $('#lSys').innerHTML = [
      ['VirtualAlloc(MEM_COMMIT)', sc.commit, 'bring a page into RAM'],
      ['VirtualFree(MEM_DECOMMIT)', sc.decommit, 'give a page back'],
      ['VirtualProtect', sc.protect, 'change access rights'],
      ['WaitForSingleObject', sc.sem_wait, 'semaphore waits'],
      ['ReleaseSemaphore', sc.sem_release, 'semaphore signals'],
    ].map(([n, v, d]) => `<tr><td><code>${n}</code><br><small>${d}</small></td><td>${fmt(v)}</td></tr>`).join('');
    this.mem.set([
      { name: 'Data the program uses', color: css('--c-fifo'), points: this.pts.touched },
      { name: 'Memory Windows charges us', color: css('--c-clock'), points: this.pts.priv },
      { name: 'RAM allowed + compressed copies', color: css('--c-budget'), dash: true, points: this.pts.budget },
    ]);
    this.faults.set([
      { name: 'Major: page brought back', color: css('--c-random'), points: this.pts.major },
      { name: 'Minor: usage check for Clock', color: css('--c-clock'), points: this.pts.minor },
    ]);
  },
  handle(line) {
    if (line.type === 'start') live.reset(line);
    else if (line.type === 'tick') live.tick(line);
    else if (line.type === 'result')
      $('#liveStatus').textContent = `Finished in ${fmtMs(line.run_ms)}. The program read or wrote memory ${fmt(line.accesses)} times. ${fmt(line.faults)} times the page it needed had been moved out, and PageForge brought it back in about ${fmtUs(line.p50_us)} each. Data lost: ${line.corruptions}.`;
    else if (line.type === 'error') $('#liveStatus').textContent = 'Engine error: ' + line.message;
  },
};
on('live', live.handle);
bindRangeLabels($('#liveForm'), framesLabel);
function startLive(over = {}) {
  const v = { ...formValues($('#liveForm')), ...over };
  const args = ['run', '--workload', v.workload, '--policy', v.policy, '--pages', String(v.pages), '--frames', String(v.frames),
    '--threads', String(v.threads), '--compressors', String(v.compressors), '--compress', v.compress ? '1' : '0',
    '--accesses', String(v.accesses || Math.round(1200000 / v.threads)), '--interval', '50', '--linger', '300'];
  live.start = null;
  $('#liveStatus').textContent = 'Starting…';
  return api.run('live', args, `live-${v.workload}-${v.policy}`).catch((e) => ($('#liveStatus').textContent = e.message));
}
$('#liveForm').addEventListener('submit', (e) => { e.preventDefault(); startLive(); });

// ================================================================== RACE
const race = { maps: {}, pts: {}, results: {}, opt: null };
(function buildRace() {
  const host = $('#raceMaps');
  for (const p of ['fifo', 'clock', 'random']) {
    const panel = el('div', { class: 'panel' },
      el('div', { class: 'panel-head' }, el('h2', {}, el('i', { style: `background:${css(POLICY_COLOR[p])}` }), POLICY_NAME[p])),
      el('canvas', { class: 'pagemap' }),
      el('p', { class: 'num', id: 'raceNum-' + p }, 'Waiting'));
    host.append(panel);
    race.maps[p] = new PageMap($('canvas', panel), null);
  }
  race.chart = new LineChart($('#raceChart'), { yFmt: fmt, xFmt: (x) => fmt(x), xLabel: 'After accesses: ' });
})();
function raceChart() {
  race.chart.set(['fifo', 'clock', 'random'].map((p) => ({ name: POLICY_NAME[p], color: css(POLICY_COLOR[p]), points: race.pts[p] || [] })));
}
function raceResult() {
  const ps = ['fifo', 'clock', 'random'].filter((p) => race.results[p]);
  if (!ps.length) return;
  const rows = ps.map((p) => ({ label: POLICY_NAME[p], value: race.results[p].faults, color: css(POLICY_COLOR[p]),
    sub: `${fmtMs(race.results[p].run_ms)} total, ${fmt(race.results[p].minor)} minor faults` }));
  if (race.opt != null) rows.push({ label: 'OPT', value: race.opt, color: css('--c-opt'), sub: 'offline optimum: the best any policy could do' });
  const host = $('#raceResult');
  hbars(host, rows);
  host.prepend(el('p', { class: 'note', style: 'margin:0 0 4px' }, 'Major faults (fewer is better)'));
}
on('race', (line, run) => {
  const p = run.slice(5);
  if (p === 'opt') {
    if (line.type === 'trace') { race.opt = line.opt; raceResult(); }
    return;
  }
  if (line.type === 'tick') {
    race.maps[p].draw(line.states, line.hand_page);
    (race.pts[p] ||= []).push([line.accesses, line.major]);
    $('#raceNum-' + p).innerHTML = `<b>${fmt(line.major)}</b> major faults, ${fmt(line.accesses)} accesses`;
    raceChart();
  } else if (line.type === 'result') {
    race.results[p] = line;
    $('#raceNum-' + p).innerHTML = `<b>${fmt(line.faults)}</b> major faults in ${fmtMs(line.run_ms)}`;
    raceResult();
  }
});
bindRangeLabels($('#raceForm'), framesLabel);
function startRace() {
  const v = formValues($('#raceForm'));
  race.pts = {}; race.results = {}; race.opt = null;
  $('#raceResult').innerHTML = '<p class="empty">Racing…</p>';
  const common = ['--workload', v.workload, '--pages', '4096', '--frames', String(v.frames), '--accesses', String(v.accesses)];
  for (const p of ['fifo', 'clock', 'random'])
    api.run('race-' + p, ['run', '--policy', p, ...common, '--interval', '80', '--linger', '200'], null);
  api.run('race-opt', ['trace', ...common], null);
}
$('#raceForm').addEventListener('submit', (e) => { e.preventDefault(); startRace(); });

// ================================================================== BELADY
const bel = { runs: {}, shown: 0 };
const BEL_REFS = [1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5];
on('belady', (line, run) => {
  const n = +run.split('-')[1];
  const r = (bel.runs[n] ||= { steps: [], result: null });
  if (line.type === 'step') r.steps.push(line);
  else if (line.type === 'belady') { r.result = line; belReady(); }
});
function belReady() {
  if (!bel.runs[3]?.result || !bel.runs[4]?.result) return;
  // Give every page a fixed frame slot (as textbooks draw it).
  for (const n of [3, 4]) {
    const r = bel.runs[n];
    let slots = Array(n).fill(-1);
    r.cols = r.steps.map((s) => {
      const now = s.frames.filter((x) => x > 0);
      const next = slots.map((p) => (now.includes(p) ? p : -1));
      for (const p of now) if (!next.includes(p)) next[next.indexOf(-1)] = p;
      slots = next;
      return { page: s.page, fault: s.fault, slots: [...next] };
    });
  }
  bel.shown = 0;
  $('#beladyStep').disabled = false;
  $('#beladyAll').disabled = false;
  belRender();
}
function belRender() {
  const out = $('#beladyOut');
  out.innerHTML = '';
  for (const n of [3, 4]) {
    const r = bel.runs[n];
    const cols = r.cols.slice(0, bel.shown);
    const faults = cols.filter((c) => c.fault).length;
    const box = el('div', { class: 'panel bel-run' });
    box.append(el('h2', { html: `<span style="white-space:nowrap">Room for ${n} pages</span> <span class="tally">faults: <b>${faults}</b>${bel.shown === 12 ? ` (a paper simulation also gives ${r.result.sim_faults}; the best possible is ${r.result.opt_faults})` : ''}</span>` }));
    const t = el('table', { class: 'bel-table' });
    const head = el('tr', {}, el('td', { class: 'rowlab' }, 'Reference'));
    BEL_REFS.forEach((p, i) => head.append(el('th', { class: i === bel.shown - 1 ? 'cur' : '' }, String(p))));
    t.append(head);
    for (let s = 0; s < n; s++) {
      const tr = el('tr', {}, el('td', { class: 'rowlab' }, `Frame ${s + 1}`));
      BEL_REFS.forEach((_, i) => {
        const c = cols[i];
        if (!c) return tr.append(el('td', { class: 'blank' }));
        const v = c.slots[s];
        tr.append(el('td', { class: c.fault && v === c.page ? 'new' : '' }, v > 0 ? String(v) : ''));
      });
      t.append(tr);
    }
    const marks = el('tr', { class: 'marks' }, el('td', { class: 'rowlab' }, ''));
    BEL_REFS.forEach((_, i) => {
      const c = cols[i];
      marks.append(el('td', { class: c ? (c.fault ? 'f' : 'h') : '' }, c ? (c.fault ? 'fault' : 'hit') : ''));
    });
    t.append(marks);
    box.append(el('div', { class: 'scroll-x' }, t));
    out.append(box);
  }
  $('#beladyStep').disabled = bel.shown >= 12;
}
function runBelady() {
  bel.runs = {};
  $('#beladyOut').innerHTML = '<p class="empty">Running…</p>';
  api.run('belady-3', ['belady', '--frames', '3'], null);
  api.run('belady-4', ['belady', '--frames', '4'], null);
}
$('#beladyRun').addEventListener('click', runBelady);
$('#beladyStep').addEventListener('click', () => { bel.shown = Math.min(12, bel.shown + 1); belRender(); });
$('#beladyAll').addEventListener('click', () => { bel.shown = 12; belRender(); });

// ================================================================== SABOTAGE
const sab = {
  map: new PageMap($('#sabMap'), $('#sabLegend')),
  chart: new LineChart($('#sabChart'), { yFmt: fmt }),
  pts: [],
};
on('sab', (line) => {
  if (line.type === 'start') { sab.pts = []; sab.on = line.sabotage; }
  if (line.type === 'tick') {
    const bad = new Set(line.corrupt_pages || []);
    sab.map.draw(line.states, line.hand_page, bad);
    $('#sabEmpty').hidden = true;
    sab.pts.push([line.t / 1000, line.corruptions]);
    sab.chart.set([{ name: 'Lost writes', color: css('--s-corrupt'), points: sab.pts }]);
    $('#sabCount').textContent = fmt(line.corruptions);
    $('#sabPages').textContent = fmt(bad.size);
    $('#sabWaits').textContent = fmt(line.waits);
    const v = $('#sabVerdict');
    v.classList.toggle('bad', line.corruptions > 0);
    v.classList.toggle('good', line.corruptions === 0);
    $('#sabText').textContent = line.corruptions > 0
      ? 'Writes were lost: a thread wrote to a page while it was being compressed, and the old copy was saved.'
      : sab.on ? 'No lost writes yet. The race window is open; keep watching.' : `Safe eviction: ${fmt(line.waits)} times a thread had to wait for a page being evicted, and no write was lost.`;
  }
  if (line.type === 'result')
    $('#sabText').textContent += ` Finished: ${fmt(line.accesses)} accesses, ${fmt(line.corruptions)} lost writes.`;
});
bindRangeLabels($('#sabForm'), framesLabel);
function startSabotage(over = {}) {
  const v = { ...formValues($('#sabForm')), ...over };
  sab.on = v.sabotage;
  $('#sabText').textContent = 'Starting…';
  return api.run('sab', ['run', '--workload', 'random', '--pages', '1024', '--frames', '128', '--threads', '4', '--compressors', '4',
    '--accesses', '40000', '--write-ratio', '0.8', '--sabotage', v.sabotage ? '1' : '0', '--race-us', String(v.race),
    '--interval', '60', '--linger', '300'], `sab-${v.sabotage ? 'on' : 'off'}`);
}
$('#sabForm').addEventListener('submit', (e) => { e.preventDefault(); startSabotage(); });

// ================================================================== BENCH
const bench = { rows: [], kind: null };
const BENCH_ARGS = {
  grid: () => ['bench', 'grid', '--workload', $('#benchWorkload').value, '--pages', '4096', '--accesses', '100000', '--phase-pages', '1024'],
  locality: () => ['bench', 'locality'],
  compression: () => ['bench', 'compression', '--workload', 'hotcold', '--frames', '512'],
  latency: () => ['bench', 'latency'],
  scaling: () => ['bench', 'scaling', '--workload', 'random', '--pages', '1024', '--frames', '128', '--accesses', '20000'],
  vmscale: () => ['bench', 'vmscale'],
};
function runBench(kind) {
  bench.rows = []; bench.kind = kind; bench.advice = null;
  $('#benchProgress').textContent = 'Running…';
  $$('[data-bench]').forEach((b) => (b.disabled = true));
  return api.run('bench', BENCH_ARGS[kind](), null);
}
$$('[data-bench]').forEach((b) => b.addEventListener('click', () => runBench(b.dataset.bench)));
on('bench', (line) => {
  if (line.type === 'progress') $('#benchProgress').textContent = `Run ${line.i + 1} of ${line.n}…`;
  else if (line.type === 'advisor') { bench.advice = line; showAdvice(line); }
  else if (line.type === 'bench_done') { $('#benchProgress').textContent = 'Done.'; renderBench(); }
  else if (line.type === 'exit') { $$('[data-bench]').forEach((b) => (b.disabled = false)); if (line.code) $('#benchProgress').textContent = 'The benchmark stopped early.'; }
  else if (!['spawned', 'bench_start'].includes(line.type)) bench.rows.push(line);
});
function showAdvice(a) {
  $('#advisor').hidden = false;
  $('#adviceText').textContent = a.text;
  $('#adviceFigs').innerHTML = [
    ['RAM it needs', fmtBytes(a.recommended_frames * 4096)],
    ['RAM saved', Math.round(a.ram_saving * 100) + '%'],
    ['Much slower below', a.cliff_frames ? fmtBytes(a.cliff_to_frames * 4096) : 'no sudden drop'],
    ['Pages in active use', fmt(Math.round(a.working_set))],
  ].map(([k, v]) => `<div><dt>${k}</dt><dd>${v}</dd></div>`).join('');
}
function panel(title, cls = '', answer = '') {
  const p = el('div', { class: 'panel ' + cls }, el('div', { class: 'panel-head' }, el('h2', {}, title)));
  if (answer) p.append(el('p', { class: 'conclusion' }, answer));
  $('#benchOut').append(p);
  return p;
}
function renderBench() {
  const out = $('#benchOut');
  out.innerHTML = '';
  const rows = bench.rows;
  const k = bench.kind;
  if (k === 'grid') {
    const grid = rows.filter((r) => r.type === 'grid_row');
    const opt = rows.filter((r) => r.type === 'opt_row');
    const frames = [...new Set(grid.map((r) => r.frames))];
    const max = Math.max(...grid.map((r) => r.run_ms)), min = Math.min(...grid.map((r) => r.run_ms));
    const p = panel('Runtime (ms) per policy and RAM budget', 'wide');
    p.append(el('p', { class: 'note', style: 'margin:0 0 8px' }, 'Frames = pages of RAM allowed (1 frame = 4 KB). Each number is how long the run took in milliseconds.'));
    const t = el('table', { class: 'heat' });
    t.append(el('tr', {}, el('th', { class: 'pol' }, 'Frames'), ...frames.map((f) => el('th', {}, String(f)))));
    const shade = (v) => {
      const a = (v - min) / (max - min || 1);
      const pct = Math.round(8 + a * 72);  // slow runs are darker blue
      return `background:color-mix(in oklab, #0F6CBD ${pct}%, #FFFFFF);color:${pct > 50 ? '#FFFFFF' : '#1B1B1B'}`;
    };
    for (const pol of ['fifo', 'clock', 'random']) {
      const tr = el('tr', {}, el('th', { class: 'pol' }, POLICY_NAME[pol]));
      for (const f of frames) {
        const r = grid.find((g) => g.policy === pol && g.frames === f);
        const best = bench.advice && f === bench.advice.recommended_frames && pol === bench.advice.best_policy;
        const td = el('td', { style: shade(r.run_ms), class: best ? 'best' : '' }, fmt(r.run_ms));
        td.addEventListener('mousemove', (e) => tip.show(e, `<b>${POLICY_NAME[pol]}, ${f} frames</b><br>${fmtMs(r.run_ms)}<br>${fmt(r.faults)} major, ${fmt(r.minor)} minor faults${best ? '<br>Advisor pick' : ''}`));
        td.addEventListener('mouseleave', () => tip.hide());
        tr.append(td);
      }
      t.append(tr);
    }
    p.append(el('div', { class: 'scroll-x' }, t), el('p', { class: 'note' }, 'Darker blue is slower. The outlined cell is the advisor\'s pick.'));
    const p1 = panel('Time taken as more RAM is allowed (lower is better)');
    const c1 = el('div', { class: 'chart' }); p1.append(c1);
    new LineChart(c1, { xFmt: (x) => String(Math.round(x)), xLabel: 'Frames: ', yFmt: (v) => fmtMs(v) }).set(
      ['fifo', 'clock', 'random'].map((pol) => ({ name: POLICY_NAME[pol], color: css(POLICY_COLOR[pol]), points: grid.filter((g) => g.policy === pol).map((g) => [g.frames, g.run_ms]) })));
    const p2 = panel('Pages brought back, with OPT as the best possible');
    const c2 = el('div', { class: 'chart' }); p2.append(c2);
    new LineChart(c2, { xFmt: (x) => String(Math.round(x)), xLabel: 'Frames: ' }).set([
      ...['fifo', 'clock', 'random'].map((pol) => ({ name: POLICY_NAME[pol], color: css(POLICY_COLOR[pol]), points: grid.filter((g) => g.policy === pol).map((g) => [g.frames, g.faults]) })),
      { name: 'OPT (offline)', color: css('--c-opt'), dash: true, points: opt.map((o) => [o.frames, o.faults]) },
    ]);
  } else if (k === 'locality') {
    const [row, col] = ['row', 'column'].map((o) => rows.find((r) => r.order === o));
    const p = panel('Same matrix, same work, different loop order', 'wide', `Yes. Reading a table column by column instead of row by row made the program ${(col.run_ms / row.run_ms).toFixed(0)} times slower, only because of how it uses memory pages.`);
    const a = el('div'), b = el('div');
    p.append(el('p', { class: 'note', style: 'margin:0 0 6px' }, 'Major page faults'), a, el('p', { class: 'note', style: 'margin:14px 0 6px' }, 'Runtime'), b);
    hbars(a, [{ label: 'Row by row', value: row.faults, color: css('--good') }, { label: 'Column', value: col.faults, color: css('--s-corrupt') }]);
    hbars(b, [{ label: 'Row by row', value: row.run_ms, color: css('--good') }, { label: 'Column', value: col.run_ms, color: css('--s-corrupt') }], { fmtV: fmtMs });
    p.append(el('p', { class: 'note' }, `Each matrix row is one page. Walking down a column touches a different page on every access, so with only part of the matrix in RAM nearly every access faults: ${(col.faults / row.faults).toFixed(0)}× more faults and ${(col.run_ms / row.run_ms).toFixed(0)}× the runtime.`));
  } else if (k === 'compression') {
    const [on, off] = [true, false].map((c) => rows.find((r) => r.compress === c));
    const p = panel('What LZ4 buys and what it costs', 'wide', `Yes. Compression stores moved-out pages in ${Math.round((1 - on.stored_bytes / off.stored_bytes) * 100)}% less memory, and the program runs only ${Math.round((on.run_ms / off.run_ms - 1) * 100)}% slower.`);
    const a = el('div'), b = el('div');
    p.append(el('p', { class: 'note', style: 'margin:0 0 6px' }, 'Memory used to hold evicted pages'), a, el('p', { class: 'note', style: 'margin:14px 0 6px' }, 'Runtime'), b);
    hbars(a, [{ label: 'LZ4', value: on.stored_bytes, color: css('--s-compressed') }, { label: 'Raw copy', value: off.stored_bytes, color: css('--c-opt') }], { fmtV: fmtBytes });
    hbars(b, [{ label: 'LZ4', value: on.run_ms, color: css('--s-compressed') }, { label: 'Raw copy', value: off.run_ms, color: css('--c-opt') }], { fmtV: fmtMs });
    p.append(el('p', { class: 'note' }, `Compression saves ${Math.round((1 - on.stored_bytes / off.stored_bytes) * 100)}% of the memory for evicted pages. It costs about ${on.compress_us.toFixed(1)} µs to compress and ${on.decompress_us.toFixed(1)} µs to decompress a page, so the run takes ${Math.round((on.run_ms / off.run_ms - 1) * 100)}% longer. A disk read takes 100 µs or more, which is why real systems (Windows, macOS, Linux zram) compress instead of swapping.`));
  } else if (k === 'latency') {
    const l = rows.find((r) => r.type === 'latency');
    const p = panel('How long one real page fault takes', 'wide', `About ${fmtUs(l.rt_p50_us)}: roughly 100 times longer than reading memory that is already in RAM, but far faster than reading from a disk.`);
    p.append(el('table', { class: 'kv', html: [
      ['Access to a resident page', fmtUs(l.resident_access_us)],
      ['Access that faults (median, includes the CPU trap)', fmtUs(l.rt_p50_us)],
      ['Access that faults (99th percentile)', fmtUs(l.rt_p99_us)],
      ['Time inside our fault handler (median)', fmtUs(l.handler_p50_us)],
      ['LZ4 compress one 4 KB page', fmtUs(l.compress_us)],
      ['LZ4 decompress one 4 KB page', fmtUs(l.decompress_us)],
      ['System calls per fault', l.syscalls_per_fault.toFixed(1)],
    ].map(([a, b]) => `<tr><td>${a}</td><td>${b}</td></tr>`).join('') }));
    p.append(el('p', { class: 'note' }, `${fmt(l.faults)} faults measured. The gap between the full access time and the handler time is the cost of the CPU trap and Windows' exception dispatch.`));
  } else if (k === 'scaling') {
    const sc = rows.filter((r) => r.type === 'scaling_row');
    const p = panel('Background compressor threads (4 workload threads)', 'wide', 'Partly. Helper threads take the work of moving pages out away from the program, but the total time stays about the same, because Windows itself becomes the bottleneck (see the next experiment).');
    const a = el('div'); p.append(a);
    hbars(a, sc.map((r) => ({ label: `${r.compressors} thr.`, value: r.run_ms, color: css('--s-compressed'), sub: `${fmt(r.evict_per_s)} evictions/s, ${fmt(r.direct)} direct reclaims, fault p50 ${fmtUs(r.p50_us)}` })), { fmtV: fmtMs });
    p.append(el('p', { class: 'note' }, 'With 0 compressor threads every fault evicts synchronously (direct reclaim). Background threads take eviction off the fault path, but the total runtime is bounded by the kernel: see "Kernel scaling".'));
  } else if (k === 'vmscale') {
    const v = rows.filter((r) => r.type === 'vmscale_row');
    const p = panel('Do Windows memory system calls scale across threads?', 'wide', `No. With ${v[v.length - 1].threads} threads, Windows handled only ${v[v.length - 1].speedup.toFixed(2)}× as many memory operations as with 1 thread. It lets only one thread at a time change a program's memory map.`);
    const a = el('div'); p.append(a);
    hbars(a, v.map((r) => ({ label: `${r.threads} thr.`, value: r.cycles_per_s, color: css('--c-clock'), sub: `${r.speedup.toFixed(2)}× the single-thread rate, ${r.us_per_cycle_per_thread.toFixed(1)} µs per cycle per thread` })), { fmtV: (x) => fmt(x) + '/s' });
    p.append(el('p', { class: 'note' }, 'Each thread commits, protects and decommits its own private pages: no shared data and no locks of ours. Throughput still drops as threads are added, because Windows serialises changes to one process\'s address space. This is why adding threads to a pager does not make it faster here.'));
  }
}

// ================================================================== REPLAY
async function loadRecordings() {
  const ul = $('#recordings');
  try {
    const files = await (await fetch('/api/recordings')).json();
    if (!files.length) { ul.innerHTML = '<li class="empty">No recordings yet. Start a live or sabotage run first.</li>'; return; }
    ul.innerHTML = '';
    for (const f of files) {
      const b = el('button', { class: 'btn small' }, 'Replay');
      b.addEventListener('click', () => replay(f));
      const m = f.match(/^(\d{4})-(\d\d)-(\d\d)T(\d\d)-(\d\d)-\d\d_(.*)\.jsonl$/);
      let label = f;
      if (m) {
        const what = m[6].startsWith('sab-') ? `Sabotage ${m[6].slice(4)}` : 'Live: ' + m[6].replace(/^live-/, '').replace('-', ' workload, ') + ' policy';
        label = `${what} (${m[3]}/${m[2]} ${m[4]}:${m[5]} UTC)`;
      }
      ul.append(el('li', {}, el('span', {}, label), b));
    }
  } catch {
    ul.innerHTML = '<li class="empty">Could not reach the dashboard server.</li>';
  }
}
let replayTimer = null;
async function replay(file) {
  clearTimeout(replayTimer);
  const text = await (await fetch('/recordings/' + encodeURIComponent(file))).text();
  const lines = text.split('\n').filter(Boolean).map((l) => JSON.parse(l));
  const target = file.includes('_sab-') ? 'sab' : 'live';
  showTab(target === 'sab' ? 'sabotage' : 'live');
  if (target === 'live') live.start = null;
  let i = 0, lastT = null;
  const step = () => {
    while (i < lines.length) {
      const l = lines[i++];
      dispatch(target, l);
      if (l.type === 'tick') {
        const next = lines.slice(i).find((x) => x.type === 'tick');
        const wait = next ? Math.max(10, next.t - l.t) : 0;
        lastT = l.t;
        if (next) { replayTimer = setTimeout(step, wait); return; }
      }
    }
  };
  step();
}
$('#replayRefresh').addEventListener('click', loadRecordings);

// ================================================================== LEARN
// ================================================================== CACHE SERVER
const cache = {
  port: 6379,
  running: false,
  points: { used: [], plain: [], budget: [] },
  t0: null,
  last: null,
  chart: new LineChart($('#cacheChart'), { xFmt: (x) => x.toFixed(0) + ' s', yFmt: (y) => (y >= 10 * 2 ** 30 ? (y / 2 ** 30).toFixed(0) + ' GB' : y >= 2 ** 30 ? (y / 2 ** 30).toFixed(1) + ' GB' : Math.round(y / 2 ** 20) + ' MB'), xLabel: 'Time ', pointTicks: false }),
  status(text, bad = false) {
    $('#cacheStatus').textContent = text;
    $('#cacheStatus').classList.toggle('bad', bad);
  },
  setRunning(on) {
    this.running = on;
    $('#cacheStart').disabled = on;
    $('#cacheStop').disabled = !on;
    for (const b of ['#fillBtn', '#verifyBtn', '#benchBtn', '#simBtn', '#hogBtn']) $(b).disabled = !on;
  },
  reset() {
    this.points = { used: [], plain: [], budget: [] };
    this.t0 = null;
    this.last = null;
    this.redraw();
    for (const id of ['cKeys', 'cUsed', 'cPlain', 'cState', 'cOps', 'cHit']) $('#' + id).textContent = '–';
    $('#cState').className = '';
  },
  redraw() {
    const p = this.points;
    // Keep the budget line from flattening the chart when RAM is plentiful.
    const top = Math.max(...p.plain.map((q) => q[1]), ...p.used.map((q) => q[1]), 16 << 20) * 1.3;
    this.chart.set([
      { name: 'RAM the cache uses', color: css('--c-clock'), points: p.used },
      { name: 'A plain cache would use', color: css('--ink-2'), points: p.plain, dash: true },
      { name: 'RAM it may use now', color: css('--c-budget'), points: p.budget.map(([x, y]) => [x, Math.min(y, top)]), dash: true },
    ]);
  },
  handle(d) {
    if (d.type === 'cache_start') {
      this.reset();
      this.setRunning(true);
      this.status(`Running on port ${d.port}. Connect with any Redis client, e.g. redis-cli -p ${d.port}`);
      return;
    }
    if (d.type === 'cache') {
      if (!this.running) { this.setRunning(true); this.status(`Running on port ${this.port}.`); }
      const t = d.t / 1000;
      if (this.t0 == null) this.t0 = t;
      const x = t - this.t0;
      const p = this.points;
      p.used.push([x, d.used]);
      p.plain.push([x, d.plain]);
      p.budget.push([x, d.budget]);
      for (const k of Object.keys(p)) if (p[k].length > 360) p[k].shift();
      this.redraw();
      $('#cKeys').textContent = fmt(d.keys);
      $('#cUsed').textContent = fmtBytes(d.used);
      $('#cPlain').textContent = fmtBytes(d.plain);
      const names = { relaxed: 'Relaxed', compressing: 'Compressing', shedding: 'At its limit' };
      $('#cState').textContent = names[d.state] || d.state;
      $('#cState').className = 'st-' + d.state;
      $('#cOps').textContent = fmt(d.ops);
      const reads = d.hits + d.misses;
      $('#cHit').textContent = reads ? (100 * d.hits / reads).toFixed(reads && d.misses ? 1 : 0) + '%' : '–';
      const saved = d.plain - d.used;
      $('#cacheNote').innerHTML = d.state === 'relaxed'
        ? (d.stored > 1 << 20
          ? `Enough RAM again. ${fmtBytes(d.stored)} of values stay compressed until someone reads them.`
          : 'Plenty of RAM: values sit in RAM as in any cache. Nothing is compressed.')
        : d.state === 'compressing'
          ? `RAM is tight: cold values are compressed. The cache holds every key in <b>${fmtBytes(d.used)}</b>, ${saved > 0 ? `<b>${fmtBytes(saved)} less</b> than a plain cache` : ''}.`
          : `Even compressed, the data does not fit in the RAM limit you set: the least-recently-used keys are dropped (${fmt(d.evicted)} so far).`;
      this.last = d;
    }
  },
};
cache.setRunning(false);
on('cache', (d) => {
  if (d.type === 'exit') {
    cache.setRunning(false);
    const msg = (d.stderr || '').split('\n').map((l) => l.trim()).filter((l) => l.startsWith('pfcache:') && !l.includes('stopped')).pop();
    cache.status(msg ? msg.replace('pfcache: ', 'Could not run: ') : 'Stopped.', !!msg);
    return;
  }
  if (d.type === 'error') { cache.setRunning(false); cache.status(d.message, true); return; }
  cache.handle(d);
});

async function tool(id, toolName, args) {
  const r = await fetch('/api/tool', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ id, tool: toolName, args }) });
  if (!r.ok) throw new Error((await r.json()).error || r.statusText);
}
async function cacheCmd(line) {
  const r = await (await fetch('/api/cache/cmd', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify({ port: cache.port, line }) })).json();
  if (r.error) throw new Error(r.error);
  return r.reply;
}

$('#cacheForm').addEventListener('submit', async (e) => {
  e.preventDefault();
  const v = formValues(e.target);
  cache.port = Number(v.port) || 6379;
  const args = ['--port', String(cache.port), '--stats', '500'];
  if (v.maxmemory) args.push('--maxmemory', v.maxmemory);
  cache.status('Starting…');
  try { await tool('cache', 'pfcache', args); } catch (err) { cache.status(err.message, true); }
});
$('#cacheStop').addEventListener('click', () => { api.stop('cache'); api.stop('hog'); });

// command console
const cliOut = $('#cliOut');
const cliHist = [];
let cliAt = 0;
function cliPrint(cls, text) {
  cliOut.append(el('span', { class: cls }, text + '\n'));
  cliOut.scrollTop = cliOut.scrollHeight;
}
$('#cacheCli').addEventListener('submit', async (e) => {
  e.preventDefault();
  const input = e.target.line;
  const line = input.value.trim();
  if (!line) return;
  cliHist.push(line);
  cliAt = cliHist.length;
  input.value = '';
  cliPrint('cmd', '> ' + line);
  try {
    const r = await cacheCmd(line);
    cliPrint(r.startsWith('(error)') ? 'err' : '', r);
  } catch (err) { cliPrint('err', err.message); }
});
$('#cacheCli').line.addEventListener('keydown', (e) => {
  if (e.key !== 'ArrowUp' && e.key !== 'ArrowDown') return;
  e.preventDefault();
  cliAt = Math.max(0, Math.min(cliHist.length, cliAt + (e.key === 'ArrowUp' ? -1 : 1)));
  e.target.value = cliHist[cliAt] || '';
});

// load tools (pfbench)
const toolOut = $('#toolOut');
function runBenchTool(mode) {
  const args = [mode, '--port', String(cache.port), '--json'];
  if (mode === 'bench') args.push('--clients', '50', '--requests', '200000', '--keys', $('#fillKeys').value, '--size', $('#fillSize').value, '--kind', $('#fillKind').value);
  else args.push('--keys', $('#fillKeys').value, '--size', $('#fillSize').value, '--kind', $('#fillKind').value);
  toolOut.textContent = { fill: 'Writing values…', verify: 'Reading every value back and comparing each byte…', bench: 'Speed test: 50 clients, 200,000 requests (90% reads)…' }[mode];
  tool('cbench', 'pfbench', args).catch((err) => (toolOut.textContent = err.message));
}
$('#fillBtn').addEventListener('click', () => runBenchTool('fill'));
$('#verifyBtn').addEventListener('click', () => runBenchTool('verify'));
$('#benchBtn').addEventListener('click', () => runBenchTool('bench'));
on('cbench', (d) => {
  if (d.type === 'fill') toolOut.innerHTML = `Wrote <b>${fmt(d.keys)}</b> keys (${fmt(d.mb)} MB of values) in ${fmtMs(d.seconds * 1000)}${d.errors ? `, <b class="bad">${fmt(d.errors)} errors</b>` : ''}.`;
  else if (d.type === 'verify') {
    const ok = !d.corrupt && !d.errors;
    toolOut.innerHTML = `Checked ${fmt(d.keys)} keys in ${fmtMs(d.seconds * 1000)}: ` +
      (ok ? `<b class="ok">every value is byte-exact</b>` : `<b class="bad">${fmt(d.corrupt)} values wrong</b>`) +
      (d.missing ? `, ${fmt(d.missing)} keys were dropped to save RAM` : ', no key missing') + '.';
  } else if (d.type === 'bench') {
    toolOut.innerHTML = `<b>${fmt(d.ops)}</b> requests/sec. Half of requests answered within <b>${fmtUs(d.p50_us)}</b>, 99% within ${fmtUs(d.p99_us)}. ` +
      `Reads found their key ${d.hits + d.misses ? (100 * d.hits / (d.hits + d.misses)).toFixed(1) : 0}% of the time.`;
  } else if (d.type === 'exit' && d.code) {
    const msg = (d.stderr || '').trim().split('\n').pop();
    if (msg) toolOut.textContent = msg.replace('pfbench: ', '');
  }
});

// memory pressure
const pressOut = $('#pressOut');
$('#simBtn').addEventListener('click', async () => {
  const mb = Number($('#simFree').value);
  try {
    await cacheCmd('PF.SIMFREE ' + mb);
    pressOut.innerHTML = mb ? `The cache now believes only <b>${mb} MB</b> of RAM is free.` : 'Pressure removed: the cache sees the real free RAM again.';
  } catch (err) { pressOut.textContent = err.message; }
});
$('#hogBtn').addEventListener('click', async () => {
  try {
    const st = await (await fetch('/api/status')).json();
    // The cache keeps max(512 MB, 10% of RAM) free for others; leave a bit less than that.
    const reserve = Math.max(512 << 20, st.totalRam / 10);
    const leaveMb = Math.max(256, Math.round((reserve - (64 << 20)) / 1048576));
    pressOut.textContent = 'pfhog is taking RAM…';
    await tool('hog', 'pfhog', [`--leave`, `${leaveMb}mb`, '--seconds', '20', '--json']);
  } catch (err) { pressOut.textContent = err.message; }
});
on('hog', (d) => {
  if (d.type === 'hog') pressOut.innerHTML = `pfhog holds <b>${fmtBytes(d.held)}</b>; Windows has <b>${fmtBytes(d.free)}</b> free. Watch the cache give RAM back. It ends in 20 s.`;
  else if (d.type === 'exit') pressOut.innerHTML = 'pfhog released its RAM. Read keys come back to RAM as they are used.';
});

const LEARN = {
  cacheram: ['RAM over time', `<p>The <b>blue</b> line is the RAM the cache really holds: values in RAM plus compressed copies plus the key index. The <b>grey dashed</b> line is what an ordinary cache would hold for the same keys. The <b>teal dashed</b> line is how much RAM the cache may use right now: the free RAM Windows reports, minus a reserve kept for other programs (or the "Most RAM" setting).</p><p>When blue drops below grey, the gap is RAM saved by compression, with no key lost.</p><p>In code: <code>engine/src/cache/keyspace.cpp</code> (keys, LRU), <code>engine/src/lib/memory.cpp</code> (budget from <code>GlobalMemoryStatusEx</code>).</p>`],
  optram: ['RAM over time', `<p>The grey line is plain memory: it holds the whole table all the time and cannot shrink. The blue line is the same program on PageForge. The dashed teal line is the RAM that is free for the program at each moment.</p>
    <p>When the free RAM drops (another program takes it), PageForge notices within 50 ms, lowers its own limit and compresses the pages the program is not using, so the blue line falls under the dashed line. Plain memory stays above it: on a real computer Windows would then push it to disk. When the RAM is free again, PageForge stops compressing and pages come back as the program uses them.</p>
    <p>While RAM is short it also tunes itself: it tries holding 10% less and keeps that only if the program does not slow down.</p>
    <p class="where">Code: <code>Memory::monitor_loop</code> in <code>engine/src/lib/memory.cpp</code>, <code>Pager::set_cap</code> and <code>Pager::tuner_loop</code> in <code>engine/src/vm/pager.cpp</code>.</p>`],
  pagemap: ['The page map', `<p>Each square is one 4 KB page of a memory region that PageForge reserved with <code>VirtualAlloc(MEM_RESERVE)</code>. Only a few of them may hold real RAM at once: that is the RAM budget.</p>
    <p><b>Blue</b> pages are in RAM. <b>Purple</b> pages were evicted and squeezed with LZ4. <b>Grey</b> pages were all zeros, so nothing needed storing. <b>Orange</b> pages are being evicted right now. Light-blue pages are in RAM but their reference bit was just cleared by the Clock hand (the square with a black outline): if nobody touches them before the hand comes round again, they are the next to go.</p>
    <p class="where">Code: <code>engine/src/vm/pager.cpp</code> (fault handler) and <code>policy.cpp</code> (Clock).</p>`],
  faults: ['Page faults', `<p>When the program touches a page that has no RAM, the CPU raises an exception. Windows passes it to our <b>vectored exception handler</b>, which acts like a tiny kernel: it picks a victim page, commits RAM for the faulting page, decompresses its old contents into it and lets the instruction run again.</p>
    <p>A <b>major fault</b> brings a page back from the compressed store. A <b>minor fault</b> is cheap: the page is still in RAM and we only record that it was used. That is how Clock gets a reference bit, because user programs cannot read the hardware's own bit (technique from Babaoglu &amp; Joy, 1981).</p>
    <p class="where">Code: <code>Pager::handle_fault</code> in <code>engine/src/vm/pager.cpp</code>.</p>`],
  compression: ['Compression, in plain words', `<p>Compression finds repetition and writes it down more briefly. "the cat the cat the cat" can be stored as "the cat" plus "repeat it 3 times".</p>
    <p>Memory pages are full of repetition: zeros, repeated words, similar records. LZ4 is a very fast compressor: about 2 µs per 4 KB page here. The <b>ratio</b> is original size divided by compressed size: 3× means a page now fits in a third of the space.</p>
    <p>Windows 10+, macOS and Linux (zram/zswap) all compress memory instead of writing it to disk first, because decompressing is about 50 times faster than reading from an SSD.</p>
    <p class="where">Code: <code>engine/src/vm/store.cpp</code>. More: <code>docs/COMPRESSION-101.md</code>.</p>`],
  threads: ['Threads and the bounded queue', `<p>With compressor threads switched on, a background thread like Linux's <b>kswapd</b> wakes up when free frames run low (low watermark) and picks victims until enough are free again (high watermark).</p>
    <p>It hands each victim to the compressor threads through a <b>bounded queue</b>, the classic producer–consumer problem. Two Win32 semaphores count the free and full slots and a critical section protects the buffer. When the queue is full the producer blocks.</p>
    <p>If no frame is free when a fault happens, the faulting thread evicts a page itself: that is a <b>direct reclaim</b>.</p>
    <p class="where">Code: <code>engine/src/vm/kswapd.cpp</code>, <code>bounded_queue.hpp</code>.</p>`],
  syscalls: ['System calls', `<p>These are the real Windows memory system calls PageForge makes, counted live:</p>
    <p><code>VirtualAlloc(MEM_COMMIT)</code> gives a page real memory. <code>VirtualFree(MEM_DECOMMIT)</code> takes it away while keeping the address reserved. <code>VirtualProtect</code> changes access rights: no access to force a fault, read-only to freeze a page during eviction, read-write for normal use.</p>
    <p>A major fault costs about 3 system calls: protect the victim, decommit it, commit the new page.</p>
    <p class="where">Code: <code>engine/src/vm/sys.cpp</code>.</p>`],
  memproof: ['Proof that the paging is real', `<p>The orange line is how much memory the workload has touched. The blue line is the extra private memory Windows itself reports for our process (<code>GetProcessMemoryInfo</code>, PrivateUsage), minus what was there at the start.</p>
    <p>If PageForge were faking it, the blue line would follow the orange one. Instead it follows the dashed teal line: the RAM budget plus the compressed copies of evicted pages. The workload touches 16 MB, but Windows only ever charges us for the budget and the (much smaller) compressed store.</p>`],
  race: ['The policy race', `<p>Three separate processes run the same access sequence under FIFO, Clock and Random. Fewer major faults means the policy kept the right pages.</p>
    <p>Clock usually has the fewest major faults on workloads with a hot set, because it gives recently used pages a second chance. It also pays for extra minor faults to track usage, so on fast compressed memory it is not always the quickest overall. The benchmarks tab shows both numbers.</p>`],
  opt: ['OPT, the optimal policy', `<p>OPT (Belady, 1966) evicts the page that will be used furthest in the future. No real system can do that, because it would need to know the future. Here it is computed offline from the recorded access trace, as a lower bound: no policy can have fewer faults.</p>
    <p class="where">Code: <code>simulate_opt</code> in <code>engine/src/vm/policy.cpp</code>.</p>`],
  belady: ['Belady\'s anomaly', `<p>In 1969 Belady, Nelson and Shedler found that FIFO can cause more page faults when given more memory. Policies with the <b>stack property</b>, such as LRU and OPT, can never do this.</p>
    <p>Here the reference string is played on real memory: page <i>k</i> is a real 4 KB page and each fault is a real trap. The fault count is read from the pager, and the simulator count is shown next to it to prove they agree.</p>`],
  sabotage: ['Why the read-only step matters', `<p>Safe eviction is: 1. make the page read-only, 2. compress it, 3. release its memory. If a thread writes during step 2 it faults, sees the page is being evicted, and waits.</p>
    <p>Sabotage skips step 1. A write can now land after the compressor read the page but before the memory is released: the saved copy is stale and the write is lost. Each thread checks every value it reads, so lost writes are detected and the page turns red.</p>
    <p>This is a time-of-check to time-of-use race. Real kernels prevent it the same way, by unmapping or write-protecting a page before writing it out.</p>
    <p class="where">Code: <code>Pager::evict_page</code> in <code>engine/src/vm/pager.cpp</code>.</p>`],
  advisor: ['How the advisor decides', `<p>It runs every policy at several RAM budgets and measures the runtime of each.</p>
    <p><b>Thrashing cliff:</b> the biggest jump in runtime between two neighbouring budgets. Below it the working set no longer fits, and the program spends its time faulting instead of working (Denning, 1968).</p>
    <p><b>Recommendation:</b> the smallest budget that already gets 90% of the possible speed-up, with the fastest policy at that budget.</p>
    <p><b>Working set:</b> the average number of distinct pages touched in a window of t references, computed from the access trace.</p>
    <p class="where">Code: <code>advise</code> in <code>engine/src/bench/bench.cpp</code>.</p>`],
};
// "About this screen": the full explanation of each tab, one click away.
Object.assign(LEARN, {
  "about-cache": [
    "Cache server",
    "<h3>What it is</h3><p>A <b>cache server that speaks the Redis protocol</b>, so any Redis client or library can use it. Programs store data with <code>SET</code> and read it back with <code>GET</code>. With plenty of free RAM it is an ordinary in-memory cache. When other programs need the RAM, it <b>compresses the values nobody is reading</b> instead of throwing them away: no key is lost. Only if you set a RAM limit and even compressed data does not fit does it drop the least-recently-used keys, as Redis does.</p>\n<h3>How your program uses it</h3><p>Start it here or run <code>pfcache.exe</code>, then connect as you would to Redis:<br><code>redis-cli -p 6379 set user:1 \"Alice\"</code><br><code>r = redis.Redis(port=6379); r.get(\"user:1\")</code><br>Every number below is measured live from the running server.</p>"
  ],
  "about-opt": [
    "Optimizer",
    "<h3>What you're seeing</h3><p><b>productdb</b> is a small shop database: it loads 1 million products (61 MB), takes 1 million orders, prints sales reports and restocks. It takes its memory from the <b>PageForge library</b>. There is no switch: PageForge watches how much RAM the computer has free. With plenty free it <b>does nothing</b> and the program runs at full speed. When another program takes the RAM, it <b>starts compressing by itself</b>; when the RAM comes back, it stops.</p>\n<h3>What it proves</h3><p>The program keeps working when RAM runs short, stays inside the RAM that is free, and gives <b>exactly the same answer</b> (checked with a checksum). Plain memory runs once first as the measuring stick: it cannot shrink, so when RAM is short, Windows would have to push it to disk. The honest price: while RAM is short, PageForge is slower than plain RAM, because pages have to be brought back.</p>"
  ],
  "about-live": [
    "Live paging",
    "<h3>What you're seeing</h3><p>A program is working on 16 MB of data but is only allowed 2 MB of real memory (RAM). Each small square is one 4 KB block of its memory, called a page. <b class=\"k-ram\">Blue</b> pages are in RAM. <b class=\"k-comp\">Purple</b> pages were moved out of RAM and shrunk with compression. When the program needs a purple page again, PageForge catches the CPU's error, brings the page back and lets the program carry on.</p>\n<h3>What it proves</h3><p>We wrote this part of an operating system ourselves, and it handles real errors from the real CPU; it is not a simulation. The <i>Is it real?</i> chart is Windows' own memory meter: it stays low while the program uses far more data.</p>"
  ],
  "about-race": [
    "Policy race",
    "<h3>What you're seeing</h3><p>When RAM is full, the operating system must pick a page to move out. The rule it uses is called a <b>policy</b>. Here three copies of the same program run side by side, each with a different rule: FIFO (move out the oldest page), Clock (skip pages used recently) and Random.</p>\n<h3>What it proves</h3><p>The rule matters. A smarter rule means fewer pages have to be brought back. OPT is the best possible score: it cheats by knowing the future, so it is worked out afterwards as the target to beat.</p>"
  ],
  "about-belady": [
    "Belady's anomaly",
    "<h3>What you're seeing</h3><p>A program uses pages 1 2 3 4 1 2 5 1 2 3 4 5, in that order, with the FIFO rule. Top: memory has room for 3 pages. Bottom: room for 4. A blue box means the page was not in memory and had to be fetched (a <b>fault</b>).</p>\n<h3>What it proves</h3><p>You would expect more memory to mean fewer faults. With FIFO it does not: 3 slots give 9 faults, 4 slots give <b>10</b>. This is a famous textbook result (1969). Here it happens on real memory, with real CPU faults.</p>"
  ],
  "about-sabotage": [
    "Sabotage",
    "<h3>What you're seeing</h3><p>Four threads keep writing to memory while four helper threads move pages out. To move a page out safely, PageForge first locks it against writing. Sabotage removes that lock on purpose. If a thread writes while its page is being moved, the write is lost and the page turns <b class=\"k-bad\">red</b>.</p>\n<h3>What it proves</h3><p>Threads sharing data need proper synchronisation, or data silently disappears. Run it once with the box ticked (lost writes appear), then unticked (always zero). This is the same reason real operating systems lock a page before writing it out.</p>"
  ],
  "about-bench": [
    "Benchmarks and advisor",
    "<h3>What you're seeing</h3><p>Measurements taken on this computer. Each button runs one experiment and shows the result as a chart with a one-line conclusion.</p>\n<h3>What it proves</h3><p>The advisor runs the program with different amounts of RAM and finds the point where it suddenly becomes many times slower (called <b>thrashing</b>). It then tells you the smallest amount of RAM that is still fast.</p>"
  ],
  "about-replay": [
    "Replay",
    "<h3>What this is for</h3><p>Every live and sabotage run is saved. Replaying one shows exactly what happened, without running anything. Use it as a backup if a live demo goes wrong in class.</p>"
  ]
});
function openLearn(key) {
  const [t, body] = LEARN[key] || ['', ''];
  $('#learnTitle').textContent = t;
  $('#learnBody').innerHTML = body;
  $('#learn').hidden = false;
  $('#learnClose').focus();
}
document.addEventListener('click', (e) => {
  const about = e.target.closest('.about');
  if (about) { openLearn(about.dataset.learn); return; }
  const b = e.target.closest('.info');
  if (b) openLearn(b.closest('[data-learn]')?.dataset.learn);
});
$('#learnClose').addEventListener('click', () => ($('#learn').hidden = true));
document.addEventListener('keydown', (e) => { if (e.key === 'Escape') $('#learn').hidden = true; });

// ================================================================== TOUR
const TOUR = [
  { tab: 'opt', text: 'This is what PageForge is for. A shop database with a 61 MB table runs twice: first on plain memory, then with PageForge. Halfway through, another program takes most of the RAM. Plain memory cannot shrink; PageForge notices by itself, compresses, and gives the RAM back when it frees up. Same answer both times. It takes about 15 seconds.', go: () => optRun('run') },
  { tab: 'live', text: 'A program needs 16 MB of memory, but we only let it have 2 MB of real RAM. Each square is one page of its memory. Blue pages are in RAM; purple pages were moved out and compressed. Watch the blue area move as the program works on different parts of its data.',
    go: () => startLive({ workload: 'phase', policy: 'clock', pages: 4096, frames: 512, threads: 1, compressors: 0, compress: true }) },
  { tab: 'live', text: 'Is it real? The blue line is Windows\' own memory meter for our program. It stays low, close to the dashed line, even though the program uses far more data. Every colour change was a real CPU fault that our code handled.' },
  { tab: 'race', text: 'When RAM is full, which page should be moved out? Three rules race on the same program. Fewer pages brought back is better. OPT is the best possible score, worked out afterwards because it needs to know the future.', go: startRace },
  { tab: 'belady', text: 'A famous surprise: with the FIFO rule, more memory can mean more faults. 3 slots give 9 faults, 4 slots give 10. Here it happens on real memory. Press "Next step" to follow it page by page.',
    go: () => { runBelady(); } },
  { tab: 'sabotage', text: 'Now we break it on purpose. The safety lock is removed while four threads write and four helpers move pages out. Every red page lost data: this is a race condition.',
    go: () => { $('#sabForm').sabotage.checked = true; startSabotage({ sabotage: true }); } },
  { tab: 'sabotage', text: 'Same test with the safety lock back on. Threads now wait for a moment instead of writing at the wrong time, and no data is lost.',
    go: () => { $('#sabForm').sabotage.checked = false; startSabotage({ sabotage: false }); } },
  { tab: 'bench', text: 'Does the way you write a loop matter? The same table is read row by row, then column by column. Column order is dozens of times slower, only because of how it uses memory pages.', go: () => runBench('locality') },
  { tab: 'bench', text: 'Finally, the advisor tries the program with different amounts of RAM, finds where it suddenly gets very slow, and recommends the smallest amount that is still fast. This takes about ten seconds.', go: () => runBench('grid') },
];let tourAt = -1;
function tourGo(i) {
  tourAt = Math.max(0, Math.min(TOUR.length - 1, i));
  const s = TOUR[tourAt];
  $('#tour').hidden = false;
  showTab(s.tab);
  $('#tourStep').textContent = `Step ${tourAt + 1} of ${TOUR.length}`;
  $('#tourText').textContent = s.text;
  $('#tourPrev').disabled = tourAt === 0;
  $('#tourNext').textContent = tourAt === TOUR.length - 1 ? 'Finish' : 'Next';
  if (s.go) s.go();
}
$('#tourBtn').addEventListener('click', () => tourGo(0));

// ================================================================== WELCOME
function showWelcome(on) {
  $('#welcome').hidden = !on;
  if (on) $('#welTour').focus();
  else localStorage.setItem('pf-welcomed', '1');
}
$('#introBtn').addEventListener('click', () => showWelcome(true));
$('#welClose').addEventListener('click', () => showWelcome(false));
$('#welTour').addEventListener('click', () => { showWelcome(false); tourGo(0); });
document.addEventListener('keydown', (e) => { if (e.key === 'Escape' && !$('#welcome').hidden) showWelcome(false); });
$('#tourNext').addEventListener('click', () => (tourAt === TOUR.length - 1 ? ($('#tour').hidden = true) : tourGo(tourAt + 1)));
$('#tourPrev').addEventListener('click', () => tourGo(tourAt - 1));
$('#tourExit').addEventListener('click', () => ($('#tour').hidden = true));

// ================================================================== boot
(async function boot() {
  connect();
  live.map.draw('.'.repeat(4096));
  opt.map.draw('');
  try {
    const s = await (await fetch('/api/status')).json();
    $('#engineState').textContent = s.engine ? 'Engine ready' : 'Engine not built: run .\\build.ps1. Replay still works.';
    $('#engineState').classList.toggle('bad', !s.engine);
    if (s.runs.includes('cache')) {
      const a = s.runArgs.cache || [];
      const i = a.indexOf('--port');
      if (i >= 0) { cache.port = Number(a[i + 1]); $('#cacheForm').port.value = a[i + 1]; }
      cache.setRunning(true);
      cache.status(`Running on port ${cache.port}.`);
    }
    if (!s.cache) cache.status('pfcache.exe not built: run .\\build.ps1', true);
  } catch {
    $('#engineState').textContent = 'Dashboard server not reachable.';
    $('#engineState').classList.add('bad');
  }
})();
