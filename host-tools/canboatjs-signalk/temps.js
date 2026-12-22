'use strict';

/*
 * temps.js — lightweight "Temperatures" page for remote monitoring.
 *
 * Why: Grafana's front end is several MB of JavaScript, which will not load
 * over the marina uplink (a few hundred kbit/s). This serves the same 3-day
 * temperature history as one ~10 KB page with a tiny inline script and
 * hand-drawn SVG, fed by a ~5 KB JSON document.
 *
 *   GET /temps       the page (served by portal-server.js, port 80)
 *   GET /api/temps   {generated, series:[{key,name,path,last,lastAt,points:[[ms,degF]...]}]}
 *
 * Data comes from the InfluxDB the Signal K plugin fills (see
 * monitoring/setup-monitoring.sh), with a READ-ONLY token read from
 * TEMPS_TOKEN_FILE (default /home/arduino/monitoring/readonly.token).
 * Signal K stores Kelvin; values are converted to degF here.
 */

const fs = require('fs');
const http = require('http');
const { SHARED_STYLE, navHtml } = require('./shared-ui');

const INFLUX = { host: '127.0.0.1', port: 8086, org: 'sensor_n2k', bucket: 'signalk' };
const TOKEN_FILE = process.env.TEMPS_TOKEN_FILE || '/home/arduino/monitoring/readonly.token';
const HOURS = 72;

const SERIES = [
  { key: 'port', name: 'Port engine', path: 'propulsion.port.temperature' },
  { key: 'stbd', name: 'Starboard engine', path: 'propulsion.starboard.temperature' },
  { key: 'oil', name: 'Starboard transmission oil', path: 'propulsion.starboard.transmission.oilTemperature' },
];

const kToF = (k) => (k - 273.15) * 9 / 5 + 32;

function influxQuery(flux) {
  return new Promise((resolve, reject) => {
    let token;
    try { token = fs.readFileSync(TOKEN_FILE, 'utf8').trim(); }
    catch (e) { return reject(new Error('read-only token missing (' + TOKEN_FILE + ')')); }
    const body = JSON.stringify({ query: flux, type: 'flux', dialect: { annotations: [], header: true } });
    const req = http.request({
      host: INFLUX.host, port: INFLUX.port, method: 'POST', timeout: 8000,
      path: '/api/v2/query?org=' + encodeURIComponent(INFLUX.org),
      headers: { Authorization: 'Token ' + token, 'Content-Type': 'application/json',
        Accept: 'application/csv', 'Content-Length': Buffer.byteLength(body) },
    }, (res) => {
      let d = '';
      res.on('data', (c) => { d += c; });
      res.on('end', () => (res.statusCode === 200 ? resolve(d) : reject(new Error('InfluxDB HTTP ' + res.statusCode))));
    });
    req.on('timeout', () => req.destroy(new Error('InfluxDB timed out')));
    req.on('error', reject);
    req.end(body);
  });
}

/* Annotated-CSV (header only) -> [{col: value}] across all tables. */
function parseCsv(text) {
  const rows = [];
  let cols = null;
  for (const line of String(text).split(/\r?\n/)) {
    if (!line.trim()) { cols = null; continue; }
    const cells = line.split(',');
    if (!cols) { cols = cells; continue; }
    const o = {};
    cols.forEach((c, i) => { o[c] = cells[i]; });
    rows.push(o);
  }
  return rows;
}

const measurementFilter = SERIES.map(s => `r._measurement == "${s.path}"`).join(' or ');

async function loadTemps() {
  const hourly = `from(bucket: "${INFLUX.bucket}")
  |> range(start: -${HOURS}h)
  |> filter(fn: (r) => r._field == "value" and (${measurementFilter}))
  |> aggregateWindow(every: 1h, fn: mean, createEmpty: false)
  |> keep(columns: ["_time", "_value", "_measurement"])`;
  const latest = `from(bucket: "${INFLUX.bucket}")
  |> range(start: -6h)
  |> filter(fn: (r) => r._field == "value" and (${measurementFilter}))
  |> last()
  |> keep(columns: ["_time", "_value", "_measurement"])`;
  const [h, l] = await Promise.all([influxQuery(hourly), influxQuery(latest)]);
  const hr = parseCsv(h);
  const lr = parseCsv(l);
  return {
    generated: Date.now(),
    hours: HOURS,
    series: SERIES.map((s) => {
      const points = hr.filter(r => r._measurement === s.path && r._value !== '')
        .map(r => [Date.parse(r._time), +kToF(parseFloat(r._value)).toFixed(1)])
        .sort((a, b) => a[0] - b[0]);
      const last = lr.find(r => r._measurement === s.path && r._value !== '');
      return {
        ...s, points,
        last: last ? +kToF(parseFloat(last._value)).toFixed(1) : null,
        lastAt: last ? Date.parse(last._time) : null,
      };
    }),
  };
}

let cache = { at: 0, body: null };
async function cachedTemps() {
  if (cache.body && Date.now() - cache.at < 20000) return cache.body;
  cache = { at: Date.now(), body: await loadTemps() };
  return cache.body;
}

const PAGE = `<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Temperatures</title>
${SHARED_STYLE}
<style>
:root { --s1: #257de0; --s2: #f47230; --s3: #00b894; --grid: #d5dce2; }
@media (prefers-color-scheme: dark) { :root { --s1: #338ced; --s2: #e76624; --s3: #00a888; --grid: #2b3742; } }
.panel { background: var(--surface); border: 1px solid var(--border); border-radius: var(--radius);
  padding: 0.7em 0.9em 0.5em; margin: 0 0 0.9em; }
.ph { display: flex; justify-content: space-between; align-items: baseline; gap: 0.8em; flex-wrap: wrap; }
.ph .nm { font-weight: 600; display: flex; align-items: center; gap: 0.5em; }
.sw { width: 0.8em; height: 0.8em; border-radius: 2px; display: inline-block; }
.cur { font-size: 1.5em; font-weight: 650; font-variant-numeric: tabular-nums; }
.cur small { font-size: 0.55em; font-weight: 400; color: var(--text-dim); margin-left: 0.4em; }
.tip { min-height: 1.3em; font-size: 0.85em; color: var(--text-dim); font-variant-numeric: tabular-nums; }
svg { width: 100%; height: auto; display: block; touch-action: pan-y; }
svg text { fill: var(--text-dim); font-size: 10px; }
table.sum { width: 100%; border-collapse: collapse; font-variant-numeric: tabular-nums; }
table.sum th, table.sum td { text-align: right; padding: 0.35em 0.5em; border-bottom: 1px solid var(--border); }
table.sum th:first-child, table.sum td:first-child { text-align: left; }
#err { color: var(--danger); }
</style></head><body>
${navHtml('temps')}
<div class="wrap">
<h1>Temperatures</h1>
<p class="sub">Last 3 days, one bar per hour (average of 15 s samples), °F. <span id="upd"></span> <span id="err"></span></p>
<div id="panels"></div>
<div class="panel"><table class="sum" id="sum"><thead><tr><th>Sensor</th><th>Now</th><th>Min</th><th>Avg</th><th>Max</th></tr></thead><tbody></tbody></table></div>
<p class="sub"><a href="/api/temps">Raw data (JSON)</a> · full charts: Grafana in the menu (slow on a weak link)</p>
</div>
<script>
var COL = ['var(--s1)', 'var(--s2)', 'var(--s3)'];
var W = 360, H = 130, L = 34, R = 6, T = 8, B = 20, NS = 'http://www.w3.org/2000/svg';
function el(n, a, t) { var e = document.createElementNS(NS, n); for (var k in a) e.setAttribute(k, a[k]); if (t != null) e.textContent = t; return e; }
function ago(ms) { var s = Math.round((Date.now() - ms) / 1000); return s < 90 ? s + ' s ago' : s < 5400 ? Math.round(s / 60) + ' min ago' : (s / 3600).toFixed(1) + ' h ago'; }
function fmtT(ms) { var d = new Date(ms); return d.toLocaleDateString(undefined, { weekday: 'short', month: 'numeric', day: 'numeric' }) + ' ' + d.toLocaleTimeString(undefined, { hour: 'numeric', minute: '2-digit' }); }
function niceMax(v) { var s = [20, 40, 60, 80, 100, 120, 160, 200, 250, 300]; for (var i = 0; i < s.length; i++) if (v <= s[i]) return s[i]; return Math.ceil(v / 50) * 50; }
function draw(s, i, t0, t1) {
  var pw = W - L - R, ph = H - T - B, hr = 3600000;
  var vals = s.points.map(function (p) { return p[1]; });
  var top = niceMax(Math.max.apply(null, vals.concat([1])));
  var y = function (v) { return T + ph - (v / top) * ph; };
  var x = function (ms) { return L + ((ms - t0) / (t1 - t0)) * pw; };
  var svg = el('svg', { viewBox: '0 0 ' + W + ' ' + H, role: 'img', 'aria-label': s.name + ' temperature, last 3 days' });
  [0, 0.5, 1].forEach(function (f) {
    var v = top * f, yy = y(v);
    svg.appendChild(el('line', { x1: L, x2: W - R, y1: yy, y2: yy, stroke: 'var(--grid)', 'stroke-width': 1 }));
    svg.appendChild(el('text', { x: L - 4, y: yy + 3, 'text-anchor': 'end' }, Math.round(v)));
  });
  var d = new Date(t0); d.setHours(24, 0, 0, 0);
  for (var m = d.getTime(); m < t1; m += 86400000) {
    var xx = x(m);
    svg.appendChild(el('line', { x1: xx, x2: xx, y1: T, y2: T + ph, stroke: 'var(--grid)', 'stroke-width': 1, 'stroke-dasharray': '2 3' }));
    svg.appendChild(el('text', { x: xx + 2, y: H - 6 }, new Date(m).toLocaleDateString(undefined, { weekday: 'short', day: 'numeric' })));
  }
  var bw = Math.max(1, (pw / (t1 - t0)) * hr - 1.5);
  s.points.forEach(function (p) {
    var x0 = x(p[0] - hr / 2) + 0.75, yy = y(p[1]);
    svg.appendChild(el('rect', { x: x0, y: yy, width: bw, height: Math.max(0, T + ph - yy), fill: COL[i], rx: Math.min(2, bw / 2) }));
  });
  var tip = document.createElement('div'); tip.className = 'tip'; tip.textContent = 'Touch the chart for hourly values';
  var hit = el('rect', { x: L, y: T, width: pw, height: ph, fill: 'transparent' });
  var show = function (ev) {
    var r = svg.getBoundingClientRect(), cx = ((ev.clientX - r.left) / r.width) * W, ms = t0 + ((cx - L) / pw) * (t1 - t0), best = null;
    s.points.forEach(function (p) { if (!best || Math.abs(p[0] - ms) < Math.abs(best[0] - ms)) best = p; });
    tip.textContent = best && Math.abs(best[0] - ms) < hr ? fmtT(best[0]) + ' — ' + best[1].toFixed(1) + ' °F' : '(no data)';
  };
  hit.addEventListener('pointermove', show); hit.addEventListener('pointerdown', show);
  svg.appendChild(hit);
  return [svg, tip];
}
function render(data) {
  var box = document.getElementById('panels'); box.innerHTML = '';
  var t1 = Math.ceil(data.generated / 3600000) * 3600000, t0 = t1 - data.hours * 3600000;
  var tb = document.querySelector('#sum tbody'); tb.innerHTML = '';
  data.series.forEach(function (s, i) {
    var p = document.createElement('div'); p.className = 'panel';
    var h = document.createElement('div'); h.className = 'ph';
    h.innerHTML = '<span class="nm"><span class="sw" style="background:' + COL[i] + '"></span>' + s.name + '</span>' +
      '<span class="cur">' + (s.last == null ? '—' : s.last.toFixed(1) + ' °F') + '<small>' + (s.lastAt ? ago(s.lastAt) : 'no data') + '</small></span>';
    p.appendChild(h);
    var r = draw(s, i, t0, t1); p.appendChild(r[0]); p.appendChild(r[1]); box.appendChild(p);
    var v = s.points.map(function (q) { return q[1]; });
    var f = function (n) { return n == null ? '—' : n.toFixed(1); };
    var mn = v.length ? Math.min.apply(null, v) : null, mx = v.length ? Math.max.apply(null, v) : null;
    var av = v.length ? v.reduce(function (a, b) { return a + b; }, 0) / v.length : null;
    var tr = document.createElement('tr');
    tr.innerHTML = '<td>' + s.name + '</td><td>' + f(s.last) + '</td><td>' + f(mn) + '</td><td>' + f(av) + '</td><td>' + f(mx) + '</td>';
    tb.appendChild(tr);
  });
  document.getElementById('upd').textContent = 'Updated ' + new Date(data.generated).toLocaleTimeString() + '.';
}
function load() {
  fetch('/api/temps').then(function (r) { return r.json(); }).then(function (d) {
    if (d.error) throw new Error(d.error);
    document.getElementById('err').textContent = ''; render(d);
  }).catch(function (e) { document.getElementById('err').textContent = 'Could not load data: ' + e.message; });
}
load(); setInterval(load, 60000);
</script></body></html>`;

/* Returns true if the request was handled. */
async function handle(req, res, url) {
  if (req.method !== 'GET') return false;
  if (url.pathname === '/temps' || url.pathname === '/temps/') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    res.end(PAGE);
    return true;
  }
  if (url.pathname === '/api/temps') {
    try {
      const body = JSON.stringify(await cachedTemps());
      res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-cache' });
      res.end(body);
    } catch (e) {
      res.writeHead(502, { 'Content-Type': 'application/json' });
      res.end(JSON.stringify({ error: e.message }));
    }
    return true;
  }
  return false;
}

module.exports = { handle, parseCsv, loadTemps };
