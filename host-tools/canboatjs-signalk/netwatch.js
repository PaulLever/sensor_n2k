'use strict';

/*
 * netwatch.js — Wi-Fi / Tailscale connectivity watchdog, run inside
 * netconfig-server.js (root, so nmcli/systemctl need no sudo).
 *
 * Why: on a weak marina link the radio stays ASSOCIATED but the data path
 * stalls (gateway unreachable, DNS dead, Tailscale "UDP blocked") and only a
 * reboot brought it back. NetworkManager sees nothing wrong, and the setup-AP
 * fallback in netconfig-server.js only fires when wlan0 cannot associate at
 * boot, so nothing recovered it.
 *
 * Every interval it probes: default gateway on wlan0, then the internet.
 *   gateway unreachable  -> "link" outage. After fail_threshold probes in a
 *                           row it escalates, one step per step_cooldown:
 *                             0  nmcli con up <profile>      (re-associate)
 *                             1  radio off/on + con up
 *                             2  restart wpa_supplicant + NetworkManager
 *                             3+ repeat 2 every 10 min; reboot once the outage has lasted
 *                                reboot_after_minutes (and uptime >=
 *                                min_uptime_minutes so it cannot boot-loop).
 *   gateway OK, internet dead -> upstream problem we cannot fix; only a
 *                           re-associate after a long time, rate limited.
 *   all OK                -> if Tailscale is not Running for several checks,
 *                           restart tailscaled.
 *
 * Does nothing while a Wi-Fi switch is pending (netconfig's own revert
 * watchdog owns the radio) or while wlan0 is hosting an AP (setup mode).
 *
 * Events persist to /etc/sensor_n2k/netwatch.json — the board has no RTC, so
 * each carries both wall time and uptime, and the file survives the reboot
 * this module may trigger.
 */

const fs = require('fs');
const os = require('os');

const LOG_FILE = '/etc/sensor_n2k/netwatch.json';
const MAX_EVENTS = 100;
const INTERNET_TARGETS = ['1.1.1.1', '8.8.8.8'];

const DEFAULTS = {
  enabled: true,
  interval_seconds: 15,
  /* Consecutive failed probes before the first action (4 x 15 s = 1 min). */
  fail_threshold: 4,
  step_cooldown_seconds: 90,
  /* Gateway fine but internet dead this many probes in a row (20 = 5 min). */
  internet_fail_threshold: 20,
  internet_action_cooldown_minutes: 10,
  /* 0 = never reboot. 6 h: a reboot cannot fix a Wi-Fi network that is simply
   * off (dock power cut), and it interrupts N2K/sensor data; it is only a last
   * resort for a stuck radio that cannot associate with a visible AP. */
  reboot_after_minutes: 360,
  min_uptime_minutes: 30,
  tailscale_restart: true,
};

function mergeConfig(raw) {
  return { ...DEFAULTS, ...(raw || {}) };
}

function createNetWatch({
  run, iface = 'wlan0', getCfg, isBusy, activeProfile, isApProfile,
  logFile = LOG_FILE, now = Date.now, uptimeS = () => os.uptime(),
  sleep = (ms) => new Promise(r => setTimeout(r, ms)), log = console.log,
}) {
  let persisted = { events: [], outages: 0, recoveries: 0, reboots: 0 };
  try {
    persisted = { ...persisted, ...JSON.parse(fs.readFileSync(logFile, 'utf8')) };
  } catch (e) {
    if (e.code !== 'ENOENT') log('[NETWATCH] log unreadable:', e.message);
  }

  let timer = null;
  let ticking = false;
  let linkFails = 0;
  let netFails = 0;
  let outage = null;            /* {since, level, lastStepAt} */
  let lastNetActionAt = 0;
  let tsChecks = 0;
  let tsBad = 0;
  let tsLastRestartAt = 0;
  let tsAvailable = true;
  let lastTs = null;            /* last observed Tailscale BackendState */
  let rebooting = false;
  let lastProbe = { kind: 'unknown', detail: 'not probed yet', at: null };

  function persist() {
    try {
      const tmp = logFile + '.tmp';
      fs.writeFileSync(tmp, JSON.stringify(persisted, null, 1));
      fs.renameSync(tmp, logFile);
    } catch (e) {
      log('[NETWATCH] cannot persist log:', e.message);
    }
  }

  function event(type, msg) {
    persisted.events.push({ ts: now(), upS: Math.round(uptimeS()), type, msg });
    if (persisted.events.length > MAX_EVENTS) {
      persisted.events.splice(0, persisted.events.length - MAX_EVENTS);
    }
    persist();
    log(`[NETWATCH] ${type}: ${msg}`);
  }

  async function defaultGateway() {
    const r = await run('ip', ['-4', 'route', 'show', 'default', 'dev', iface]);
    const m = r.stdout.match(/default via (\d+\.\d+\.\d+\.\d+)/);
    return m ? m[1] : null;
  }

  async function ping(addr, count = 2) {
    const r = await run('ping', ['-c', String(count), '-W', '2', '-I', iface, addr],
      { timeoutMs: 12000 });
    return r.ok;
  }

  async function probe(profile) {
    if (!profile) return { kind: 'link', detail: `${iface} has no active connection` };
    const gw = await defaultGateway();
    if (!gw) return { kind: 'link', detail: 'no default route' };
    if (!(await ping(gw))) return { kind: 'link', detail: `gateway ${gw} not answering` };
    for (const t of INTERNET_TARGETS) {
      if (await ping(t, 1)) return { kind: 'ok', detail: `gateway ${gw} and internet reachable` };
    }
    return { kind: 'internet', detail: `gateway ${gw} answers but the internet does not` };
  }

  async function reassociate(profile) {
    return profile
      ? run('nmcli', ['con', 'up', profile, 'ifname', iface], { timeoutMs: 45000 })
      : run('nmcli', ['dev', 'connect', iface], { timeoutMs: 45000 });
  }

  async function escalate(cfg, profile) {
    const level = outage.level;
    outage.lastStepAt = now();
    outage.level++;
    if (level === 0) {
      const r = await reassociate(profile);
      event('step', `1: re-associate "${profile || iface}" -> ${r.ok ? 'ok' : 'failed: ' + r.error}`);
    } else if (level === 1) {
      await run('nmcli', ['radio', 'wifi', 'off']);
      await sleep(3000);
      await run('nmcli', ['radio', 'wifi', 'on']);
      await sleep(8000);
      const r = await reassociate(profile);
      event('step', `2: Wi-Fi radio off/on, re-associate -> ${r.ok ? 'ok' : 'failed: ' + r.error}`);
    } else {
      const r = await run('systemctl', ['restart', 'wpa_supplicant.service', 'NetworkManager.service'],
        { timeoutMs: 60000 });
      await sleep(15000);
      const r2 = await reassociate(null);
      event('step', `3: restarted wpa_supplicant + NetworkManager (${r.ok ? 'ok' : 'failed: ' + r.error}), ` +
        `connect -> ${r2.ok ? 'ok' : 'failed: ' + r2.error}`);
    }
  }

  async function maybeReboot(cfg) {
    if (rebooting) return true;
    if (!cfg.reboot_after_minutes || !outage) return false;
    const mins = (now() - outage.since) / 60000;
    if (mins < cfg.reboot_after_minutes) return false;
    if (uptimeS() < cfg.min_uptime_minutes * 60) return false;
    rebooting = true;
    persisted.reboots++;
    event('reboot', `link down ${Math.round(mins)} min, recovery steps did not help — rebooting`);
    await run('systemctl', ['reboot'], { timeoutMs: 20000 });
    return true;
  }

  async function tailscaleState() {
    const r = await run('tailscale', ['status', '--json'], { timeoutMs: 15000 });
    if (!r.ok && /ENOENT|not found/i.test(r.error || '')) { tsAvailable = false; return null; }
    try { return JSON.parse(r.stdout).BackendState; } catch (e) { return 'Unknown'; }
  }

  async function checkTailscale(cfg) {
    if (!cfg.tailscale_restart || !tsAvailable) return;
    if (tsChecks++ % 4 !== 0) return;       /* first check at once, then about once a minute */
    const st = await tailscaleState();
    if (st === null) return;
    lastTs = st;
    if (['Running', 'Stopped', 'NeedsLogin', 'NeedsMachineAuth'].includes(st)) { tsBad = 0; return; }
    tsBad++;
    if (tsBad >= 3 && now() - tsLastRestartAt > 10 * 60000) {
      tsLastRestartAt = now();
      tsBad = 0;
      const r = await run('systemctl', ['restart', 'tailscaled.service'], { timeoutMs: 60000 });
      event('tailscale', `state "${st}" for 3 checks while the network is fine — restarted tailscaled ` +
        `(${r.ok ? 'ok' : 'failed: ' + r.error})`);
    }
  }

  function reset() { linkFails = 0; netFails = 0; }

  async function tick() {
    const cfg = mergeConfig(getCfg());
    if (!cfg.enabled || isBusy()) { reset(); return; }
    const profile = await activeProfile();
    if (profile && await isApProfile(profile)) { reset(); return; }

    const p = await probe(profile);
    lastProbe = { ...p, at: now() };

    if (p.kind === 'ok') {
      if (outage) {
        const s = Math.round((now() - outage.since) / 1000);
        persisted.recoveries++;
        event('recovered', `link back after ${s} s (reached step ${outage.level})`);
        outage = null;
      }
      reset();
      await checkTailscale(cfg);
      return;
    }

    if (p.kind === 'internet') {
      linkFails = 0;
      netFails++;
      if (netFails >= cfg.internet_fail_threshold &&
          now() - lastNetActionAt > cfg.internet_action_cooldown_minutes * 60000) {
        lastNetActionAt = now();
        const r = await reassociate(profile);
        event('upstream', `${p.detail} for ${netFails} probes — re-associated (${r.ok ? 'ok' : 'failed: ' + r.error})`);
      }
      return;
    }

    netFails = 0;
    linkFails++;
    if (!outage) {
      if (linkFails < cfg.fail_threshold) return;
      outage = { since: now() - (linkFails - 1) * cfg.interval_seconds * 1000, level: 0, lastStepAt: 0 };
      persisted.outages++;
      event('outage', `${p.detail} (${linkFails} probes in a row)`);
    }
    if (await maybeReboot(cfg)) return;
    /* After the three real steps, repeat the heavy one only every 10 min. */
    const cooldownS = outage.level >= 3 ? Math.max(cfg.step_cooldown_seconds, 600) : cfg.step_cooldown_seconds;
    if (now() - outage.lastStepAt >= cooldownS * 1000) {
      await escalate(cfg, profile);
    }
  }

  async function safeTick() {
    if (ticking) return;
    ticking = true;
    try { await tick(); } catch (e) { log('[NETWATCH] tick error:', e.message); }
    ticking = false;
  }

  function start() {
    if (timer) return;
    const cfg = mergeConfig(getCfg());
    event('start', `link watchdog ${cfg.enabled ? 'running' : 'disabled'} ` +
      `(probe every ${cfg.interval_seconds} s, act after ${cfg.fail_threshold} failures)`);
    timer = setInterval(safeTick, cfg.interval_seconds * 1000);
  }

  function stop() { clearInterval(timer); timer = null; }

  function summary() {
    return {
      enabled: mergeConfig(getCfg()).enabled,
      lastProbe,
      tailscale: lastTs,
      outageActive: !!outage,
      outageSince: outage ? outage.since : null,
      outages: persisted.outages,
      recoveries: persisted.recoveries,
      reboots: persisted.reboots,
      events: persisted.events.slice(-20),
    };
  }

  /* Let netconfig-server.js put its own entries in the same persisted log. */
  return { start, stop, tick: safeTick, summary, note: event };
}

module.exports = { createNetWatch, DEFAULTS, mergeConfig };
