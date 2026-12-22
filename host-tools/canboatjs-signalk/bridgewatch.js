'use strict';

/*
 * bridgewatch.js — watchdog + logger for the 2.4 GHz bridge access point
 * (ap0, "UNOQ-Bridge"), run inside netconfig-server.js (root).
 *
 * Why: on 2026-12-17 the bridge went deaf for 7+ hours. NetworkManager still
 * reported ap0 "connected" with its address, but the radio firmware (ath10k)
 * had logged `failed to flush transmit queue` and the AP received nothing, so
 * the third-party 2.4 GHz sensor could not rejoin. Nothing noticed, and the
 * kernel/journal logs held almost nothing to diagnose it with.
 *
 * "Is NetworkManager happy" cannot detect that, so this watches what actually
 * matters — are clients associated — and keeps a record:
 *
 *   every interval   ap0 present/addressed? NM state? associated stations
 *                    (`iw dev ap0 station dump`: MAC, signal, rx/tx packets,
 *                    inactive time), ap0 packet counters, wlan0 BSSID/channel/
 *                    signal (roams matter: the AP shares the radio), and new
 *                    ath10k/wlan0/ap0 kernel messages.
 *   events (persisted, with wall time AND uptime — there is no RTC):
 *                    client joined / left (with how long it had been there),
 *                    uplink roam, firmware errors, recovery steps and whether
 *                    they brought a client back.
 *
 * Recovery triggers (never while a Wi-Fi switch is pending):
 *   - ap0 missing / no address / NM not "connected" for down_samples samples;
 *   - every known client has been gone >= missing_minutes (a deaf AP looks
 *     exactly like a device that is switched off — so the retry interval backs
 *     off: step_cooldown_minutes, doubling, capped at max_backoff_minutes);
 *   - a firmware error with no client associated for >= fw_quiet_minutes.
 *   It does NOT act while any station is associated: the AP is demonstrably
 *   working for that client, and a bounce would kick it.
 *
 * Recovery ladder (wlan0, the uplink + Tailscale path, is never touched):
 *   1  nmcli con down/up the bridge profile
 *   2  delete + recreate the ap0 virtual interface (rebuilds the firmware vdev)
 *   3  re-raise the whole hotspot profile + Docker forwarding rules
 */

const fs = require('fs');
const os = require('os');

const LOG_FILE = '/etc/sensor_n2k/bridgewatch.json';
const MAX_EVENTS = 200;
const MAX_SAMPLES = 240;                 /* 1 h at 15 s */
const IW = ['/usr/sbin/iw', '/sbin/iw', 'iw'];

const DEFAULTS = {
  enabled: true,
  interval_seconds: 15,
  down_samples: 3,
  missing_minutes: 10,
  fw_quiet_minutes: 3,
  step_cooldown_minutes: 10,
  max_backoff_minutes: 120,
  settle_seconds: 90,
  client_memory_hours: 72,
};

function mergeConfig(raw) { return { ...DEFAULTS, ...(raw || {}) }; }

/* `iw dev ap0 station dump` -> [{mac, inactiveMs, rxPackets, txPackets, signal, connectedS}] */
function parseStations(text) {
  const out = [];
  let cur = null;
  for (const line of String(text || '').split('\n')) {
    const h = line.match(/^Station\s+([0-9a-f:]{17})/i);
    if (h) { cur = { mac: h[1].toLowerCase() }; out.push(cur); continue; }
    if (!cur) continue;
    let m;
    if ((m = line.match(/inactive time:\s*(\d+)/))) cur.inactiveMs = +m[1];
    else if ((m = line.match(/rx packets:\s*(\d+)/))) cur.rxPackets = +m[1];
    else if ((m = line.match(/tx packets:\s*(\d+)/))) cur.txPackets = +m[1];
    else if ((m = line.match(/^\s*signal:\s*(-?\d+)/))) cur.signal = +m[1];
    else if ((m = line.match(/connected time:\s*(\d+)/))) cur.connectedS = +m[1];
  }
  return out;
}

/* `iw dev wlan0 link` -> {bssid, freq, signal} | null */
function parseLink(text) {
  const t = String(text || '');
  const b = t.match(/Connected to ([0-9a-f:]{17})/i);
  if (!b) return null;
  const f = t.match(/freq:\s*(\d+)/);
  const s = t.match(/signal:\s*(-?\d+)/);
  return { bssid: b[1].toLowerCase(), freq: f ? +f[1] : null, signal: s ? +s[1] : null };
}

/* `ip neigh show dev ap0` -> {mac: ip} */
function parseNeigh(text) {
  const m = {};
  for (const line of String(text || '').split('\n')) {
    const r = line.match(/^(\d+\.\d+\.\d+\.\d+)\s.*lladdr\s+([0-9a-f:]{17})/i);
    if (r) m[r[2].toLowerCase()] = r[1];
  }
  return m;
}

/* dmesg lines of interest: [ 470179.363009] ath10k_snoc ...: failed to flush ... */
const FW_RE = /(ath10k|wlan0|ap0).*(fail|error|crash|timeout|timed out|reset|recover|bcn tmpl|beacon)/i;
function parseDmesg(text) {
  const out = [];
  for (const line of String(text || '').split('\n')) {
    const m = line.match(/^\[\s*(\d+\.\d+)\]\s*(.*)$/);
    if (m && FW_RE.test(m[2])) out.push({ t: parseFloat(m[1]), msg: m[2].slice(0, 200) });
  }
  return out;
}

function createBridgeWatch({
  run, nm, getCfg, getBridgeCfg, isBusy, ensureIface, afterUp, reraise,
  logFile = LOG_FILE, now = Date.now, uptimeS = () => os.uptime(),
  sleep = (ms) => new Promise(r => setTimeout(r, ms)), log = console.log,
}) {
  let persisted = { events: [], clients: {}, recoveries: 0, recovered: 0 };
  try {
    persisted = { ...persisted, ...JSON.parse(fs.readFileSync(logFile, 'utf8')) };
  } catch (e) {
    if (e.code !== 'ENOENT') log('[BRIDGEWATCH] log unreadable:', e.message);
  }

  let timer = null;
  let ticking = false;
  let iwPath = null;
  let downSamples = 0;
  let lastRx = null;
  let lastUp = null;
  let lastWlan = null;
  let lastDmesgT = null;
  let lastFwAt = 0;
  let present = new Map();       /* mac -> station currently associated */
  let attempt = 0;               /* recovery attempts since a client was last seen */
  let lastActionAt = 0;
  let pending = null;            /* {step, at, how} awaiting verification */
  let samples = [];
  let lastSample = null;
  let lastPersistAt = 0;

  function persist() {
    try {
      const tmp = logFile + '.tmp';
      fs.writeFileSync(tmp, JSON.stringify(persisted, null, 1));
      fs.renameSync(tmp, logFile);
    } catch (e) { log('[BRIDGEWATCH] cannot persist log:', e.message); }
  }

  function event(type, msg) {
    persisted.events.push({ ts: now(), upS: Math.round(uptimeS()), type, msg });
    if (persisted.events.length > MAX_EVENTS) persisted.events.splice(0, persisted.events.length - MAX_EVENTS);
    persist();
    log(`[BRIDGEWATCH] ${type}: ${msg}`);
  }

  async function iw(args) {
    if (iwPath) return run(iwPath, args);
    let last = { ok: false, stdout: '', error: 'iw not found' };
    for (const p of IW) {
      last = await run(p, args);
      if (last.ok || !/ENOENT|not found/i.test(last.error || '')) { iwPath = p; return last; }
    }
    return last;
  }

  function fmtDur(ms) {
    const s = Math.round(ms / 1000);
    if (s < 120) return s + ' s';
    if (s < 7200) return Math.round(s / 60) + ' min';
    return (s / 3600).toFixed(1) + ' h';
  }

  async function readCounter(iface, name) {
    try { return parseInt(fs.readFileSync(`/sys/class/net/${iface}/statistics/${name}`, 'utf8'), 10); }
    catch (e) { return null; }
  }

  async function collect(bridge) {
    const ifn = bridge.ifname;
    const s = { t: now(), iface: ifn };
    const dev = await run('nmcli', ['-t', '-f', 'DEVICE,STATE', 'dev']);
    const line = (dev.stdout || '').split('\n').find(l => l.startsWith(ifn + ':'));
    s.nmState = line ? line.split(':')[1] : 'absent';
    const addr = await run('ip', ['-4', '-br', 'addr', 'show', 'dev', ifn]);
    s.hasIp = /\d+\.\d+\.\d+\.\d+\//.test(addr.stdout || '');
    s.rx = await readCounter(ifn, 'rx_packets');
    s.tx = await readCounter(ifn, 'tx_packets');
    s.rxDelta = (lastRx !== null && s.rx !== null) ? s.rx - lastRx : null;
    lastRx = s.rx;
    const st = await iw(['dev', ifn, 'station', 'dump']);
    s.stations = st.ok ? parseStations(st.stdout) : [];
    s.stationsKnown = st.ok;
    const nb = await run('ip', ['neigh', 'show', 'dev', ifn]);
    const ips = parseNeigh(nb.stdout);
    s.stations.forEach(x => { x.ip = ips[x.mac] || null; });
    s.neigh = ips;
    const lk = await iw(['dev', 'wlan0', 'link']);
    s.uplink = lk.ok ? parseLink(lk.stdout) : null;
    return s;
  }

  function trackClients(s) {
    const cur = new Map(s.stations.map(x => [x.mac, x]));
    for (const [mac, x] of cur) {
      if (!present.has(mac)) {
        const known = persisted.clients[mac];
        const gone = known && !known.neverSeen ? fmtDur(now() - known.lastSeen) : null;
        event('client-join', `${mac}${x.ip ? ' ' + x.ip : ''} associated` +
          `${x.signal != null ? ' (' + x.signal + ' dBm)' : ''}` +
          `${gone ? ', last seen ' + gone + ' ago' : (known ? ', first association since it was registered (' + fmtDur(now() - known.firstSeen) + ' after registration)' : ', first time seen')}`);
      }
      persisted.clients[mac] = { lastSeen: now(), ip: x.ip || (persisted.clients[mac] || {}).ip || null,
        signal: x.signal != null ? x.signal : null, firstSeen: (persisted.clients[mac] || {}).firstSeen || now(),
        expected: (persisted.clients[mac] || {}).expected, label: (persisted.clients[mac] || {}).label };
    }
    for (const [mac, x] of present) {
      if (!cur.has(mac)) {
        event('client-leave', `${mac}${x.ip ? ' ' + x.ip : ''} no longer associated ` +
          `(last signal ${x.signal != null ? x.signal + ' dBm' : '?'}, ` +
          `inactive ${x.inactiveMs != null ? Math.round(x.inactiveMs / 1000) + ' s' : '?'})`);
      }
    }
    present = cur;
  }

  function trackUplink(s) {
    const u = s.uplink;
    if (lastWlan && u && (u.bssid !== lastWlan.bssid || u.freq !== lastWlan.freq)) {
      event('uplink-roam', `wlan0 ${lastWlan.bssid} ${lastWlan.freq} MHz -> ${u.bssid} ${u.freq} MHz ` +
        `(${u.signal} dBm); bridge clients: ${s.stations.length}`);
    } else if (lastWlan && !u) event('uplink-lost', `wlan0 not associated; bridge clients: ${s.stations.length}`);
    else if (!lastWlan && u && samples.length) event('uplink-up', `wlan0 ${u.bssid} ${u.freq} MHz (${u.signal} dBm)`);
    lastWlan = u;
  }

  async function trackKernel() {
    const r = await run('dmesg', []);
    if (!r.ok) return;
    const hits = parseDmesg(r.stdout);
    const upNow = uptimeS();
    if (lastDmesgT === null) {            /* first pass: just remember where "now" is */
      lastDmesgT = hits.length ? hits[hits.length - 1].t : 0;
      return;
    }
    for (const h of hits.filter(x => x.t > lastDmesgT).slice(-5)) {
      lastFwAt = now();
      event('radio-log', `kernel +${Math.round(h.t)}s (${Math.round(upNow - h.t)} s ago): ${h.msg}`);
    }
    if (hits.length) lastDmesgT = Math.max(lastDmesgT, hits[hits.length - 1].t);
  }

  async function recover(step, why, bridge) {
    attempt++;
    lastActionAt = now();
    persisted.recoveries++;
    const con = bridge.con_name;
    let how;
    if (step === 1) {
      await nm(['con', 'down', con]);
      await sleep(2000);
      const r = await nm(['con', 'up', con, 'ifname', bridge.ifname], { timeoutMs: 40000 });
      how = `bounced profile "${con}" -> ${r.ok ? 'ok' : 'failed: ' + r.error}`;
    } else if (step === 2) {
      await nm(['con', 'down', con]);
      await iw(['dev', bridge.ifname, 'del']);
      await sleep(3000);
      const c = await ensureIface(bridge.ifname);
      await sleep(3000);
      const r = await nm(['con', 'up', con, 'ifname', bridge.ifname], { timeoutMs: 40000 });
      how = `rebuilt ${bridge.ifname} (iface ${c.ok ? 'ok' : 'failed: ' + c.error}), profile -> ` +
        `${r.ok ? 'ok' : 'failed: ' + r.error}`;
    } else {
      const r = await reraise();
      how = `re-raised hotspot -> ${r.ok ? 'ok' : 'failed: ' + r.error}`;
    }
    if (afterUp) { try { await afterUp(); } catch (e) { /* best effort */ } }
    pending = { step, at: now(), how };
    lastRx = null;
    event('recover', `step ${step} (${why}): ${how}`);
  }

  function nm(args, opts) { return run('nmcli', args, opts); }

  function backoffMs(cfg) {
    const base = cfg.step_cooldown_minutes * 60000;
    return Math.min(base * Math.pow(2, Math.max(0, attempt - 1)), cfg.max_backoff_minutes * 60000);
  }

  async function tick() {
    const cfg = mergeConfig(getCfg());
    const bridge = getBridgeCfg();
    if (!cfg.enabled || !bridge || !bridge.enabled || !bridge.ifname || isBusy()) {
      downSamples = 0; present = new Map(); lastWlan = null; return;
    }
    const s = await collect(bridge);
    lastSample = s;
    /* First run with no history: anything the ARP table already knows on this
     * AP was a client at some point — remember it, so a bridge that is ALREADY
     * deaf when the watchdog starts is still recognised as having lost one. */
    if (!Object.keys(persisted.clients).length && s.neigh) {
      for (const [mac, ip] of Object.entries(s.neigh)) {
        persisted.clients[mac] = { lastSeen: now(), firstSeen: now(), ip, signal: null, seeded: true };
        event('client-seed', `${mac} ${ip} remembered from the ARP table (not currently associated)`);
      }
    }
    trackClients(s);
    trackUplink(s);
    await trackKernel();
    if (lastUp !== null && lastUp !== (s.nmState === 'connected' && s.hasIp)) {
      event('ap-state', `${bridge.ifname} ${s.nmState}${s.hasIp ? ', addressed' : ', no address'}`);
    }
    const up = s.nmState === 'connected' && s.hasIp;
    lastUp = up;
    samples.push({ t: s.t, up, n: s.stations.length, rxd: s.rxDelta,
      ch: s.uplink ? s.uplink.freq : null, sig: s.uplink ? s.uplink.signal : null });
    if (samples.length > MAX_SAMPLES) samples.shift();

    if (s.stations.length) {
      if (now() - lastPersistAt > 300000) { lastPersistAt = now(); persist(); }
      if (pending) {
        persisted.recovered++;
        event('recovered', `a client is back ${fmtDur(now() - pending.at)} after step ${pending.step}`);
        pending = null;
      }
      attempt = 0;
      downSamples = 0;
      return;
    }

    if (pending && now() - pending.at < cfg.settle_seconds * 1000) return;   /* let clients rejoin */
    if (pending) { event('no-effect', `no client within ${cfg.settle_seconds} s of step ${pending.step}`); pending = null; }

    /* Forget clients we have not seen for a long time; they are not "expected". */
    const horizon = now() - cfg.client_memory_hours * 3600000;
    const expected = Object.entries(persisted.clients).filter(([, c]) => c.expected || c.lastSeen >= horizon);
    const lastClientAt = expected.reduce((m, [, c]) => Math.max(m, c.lastSeen), 0);
    const gone = lastClientAt ? now() - lastClientAt : 0;

    let why = null;
    if (!up) {
      downSamples++;
      if (downSamples >= cfg.down_samples && uptimeS() > 180) why = `${bridge.ifname} ${s.nmState}${s.hasIp ? '' : ', no address'}`;
    } else {
      downSamples = 0;
      if (expected.length && gone >= cfg.missing_minutes * 60000) {
        why = `no client for ${fmtDur(gone)} (rx packets +${s.rxDelta == null ? '?' : s.rxDelta}/sample)`;
      } else if (expected.length && lastFwAt && now() - lastFwAt < 10 * 60000 &&
                 gone >= cfg.fw_quiet_minutes * 60000) {
        why = `radio error ${fmtDur(now() - lastFwAt)} ago and no client for ${fmtDur(gone)}`;
      }
    }
    if (!why) return;
    if (now() - lastActionAt < backoffMs(cfg)) return;
    const step = Math.min(attempt, 2) + 1;
    await recover(step, why, bridge);
  }

  async function safeTick() {
    if (ticking) return;
    ticking = true;
    try { await tick(); } catch (e) { log('[BRIDGEWATCH] tick error:', e.message); }
    ticking = false;
  }

  /* Manual trigger for GET/POST /api/bridge/watch/recover?step=N */
  async function manualRecover(step) {
    const bridge = getBridgeCfg();
    if (!bridge || !bridge.enabled) return { ok: false, error: 'bridge is not enabled' };
    if (ticking) return { ok: false, error: 'watchdog busy, try again in a few seconds' };
    ticking = true;
    try { await recover(Math.min(Math.max(step | 0, 1), 3), 'manual', bridge); return { ok: true }; }
    catch (e) { return { ok: false, error: e.message }; }
    finally { ticking = false; }
  }

  /* Tell the watchdog a device is supposed to be on this AP (it starts the
   * "gone for X minutes" clock now if the device has never been seen). */
  function expectClient(mac, label) {
    mac = String(mac || '').toLowerCase();
    if (!/^[0-9a-f]{2}(:[0-9a-f]{2}){5}$/.test(mac)) return { ok: false, error: 'invalid MAC address' };
    const c = persisted.clients[mac] || { firstSeen: now(), lastSeen: now(), ip: null, signal: null, neverSeen: true };
    c.expected = true;
    if (label) c.label = String(label).slice(0, 40);
    persisted.clients[mac] = c;
    event('client-expect', `${mac}${label ? ' (' + label + ')' : ''} registered as an expected bridge client`);
    return { ok: true };
  }

  function start() {
    if (timer) return;
    const cfg = mergeConfig(getCfg());
    event('start', `bridge watchdog ${cfg.enabled ? 'running' : 'disabled'} (sample every ` +
      `${cfg.interval_seconds} s, recover after ${cfg.missing_minutes} min without a client)`);
    timer = setInterval(safeTick, cfg.interval_seconds * 1000);
  }

  function stop() { clearInterval(timer); timer = null; }

  function summary(detail) {
    const stations = lastSample ? lastSample.stations : [];
    const o = {
      enabled: mergeConfig(getCfg()).enabled,
      apUp: lastUp,
      stations,
      clients: persisted.clients,
      attempt,
      pending: pending ? { step: pending.step, at: pending.at } : null,
      recoveries: persisted.recoveries,
      recovered: persisted.recovered,
      lastSample: lastSample ? { t: lastSample.t, nmState: lastSample.nmState, hasIp: lastSample.hasIp,
        rx: lastSample.rx, tx: lastSample.tx, rxDelta: lastSample.rxDelta, uplink: lastSample.uplink } : null,
      events: persisted.events.slice(detail ? -MAX_EVENTS : -20),
    };
    if (detail) o.samples = samples;
    return o;
  }

  return { start, stop, tick: safeTick, summary, manualRecover, expectClient };
}

module.exports = { createBridgeWatch, DEFAULTS, mergeConfig, parseStations, parseLink, parseNeigh, parseDmesg };
