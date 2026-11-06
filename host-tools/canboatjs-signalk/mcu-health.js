'use strict';

/*
 * mcu-health.js — tracks the STM32's health from the diagnostic frames
 * (spi_bridge.c: DIAG_CAN_ID 'D' + DIAG2_CAN_ID 'E') and makes failures
 * impossible to miss:
 *
 *   - MCU resets: the firmware reports its reset cause + a boot id every
 *     2 s. A new boot id (or the uptime counter running backwards) is a
 *     reset. Watchdog resets are counted forever in a persistent log
 *     (the firmware's own counter is retained RAM, so it dies at power-off).
 *   - MCU silent: no diagnostic frame for SILENT_MS means the STM32 is hung
 *     or the SPI link is dead. Nothing else raises this — before this
 *     existed an MCU hang looked like "no data" for days.
 *
 * Surfaces: local-bus 'busstate' broadcasts (bus-monitor banner), Signal K
 * paths sensors.mcu.* and notifications.sensorN2k.* , and the log file.
 */

const fs = require('fs');

const LOG_FILE     = '/etc/sensor_n2k/mcu-resets.json';
const SILENT_MS    = 15000;
const MAX_EVENTS   = 50;

const CAUSE_BITS = [
  [0x01, 'watchdog'], [0x02, 'power-on'], [0x04, 'reset pin'],
  [0x08, 'software'], [0x10, 'brown-out'], [0x20, 'cpu lockup'], [0x40, 'other'],
];
const CAUSE_WATCHDOG = 0x01;
const CAUSE_ALARMING = 0x01 | 0x20;   /* watchdog, lockup */

function causeNames(mask) {
  const n = CAUSE_BITS.filter(([b]) => mask & b).map(([, name]) => name);
  return n.length ? n.join('+') : 'unknown';
}

function createMcuHealth({ sendDelta, broadcast, file = LOG_FILE, now = Date.now }) {
  let st = {
    totalWatchdog: 0,       /* lifetime watchdog resets seen by this host   */
    unacked: 0,             /* alarming resets nobody has acknowledged yet  */
    lastBootId: null,
    events: [],             /* newest last: {ts, causeMask, cause, bootId, alarming} */
  };

  try {
    st = { ...st, ...JSON.parse(fs.readFileSync(file, 'utf8')) };
  } catch (e) {
    if (e.code !== 'ENOENT') console.error('[MCU] reset log unreadable:', e.message);
  }

  let lastDiagAt = now();      /* grace period after bridge start */
  let lastUptimeS = null;
  let uptimeDropped = false;
  let silent = false;
  let silentSince = null;
  let live = { resetCause: null, bootId: null, wdtSincePower: null, stormTrips: null };

  function persist() {
    try {
      const tmp = file + '.tmp';
      fs.writeFileSync(tmp, JSON.stringify(st, null, 1));
      fs.renameSync(tmp, file);
    } catch (e) {
      console.error('[MCU] cannot persist reset log:', e.message);
    }
  }

  function summary() {
    const last = st.events.length ? st.events[st.events.length - 1] : null;
    return {
      mcuWatchdogResets: st.totalWatchdog,
      mcuUnackedResets: st.unacked,
      mcuLastReset: last,
      mcuResetLog: st.events.slice(-10),
      mcuBootCause: live.resetCause === null ? null : causeNames(live.resetCause),
      mcuBootId: live.bootId,
      mcuStormTrips: live.stormTrips,
      mcuSilent: silent,
      mcuSilentSince: silentSince,
    };
  }

  function push() {
    broadcast({ type: 'busstate', ...summary() });
  }

  function skValues() {
    const last = st.events.length ? st.events[st.events.length - 1] : null;
    const values = [
      { path: 'sensors.mcu.watchdogResets', value: st.totalWatchdog },
      { path: 'sensors.mcu.unacknowledgedResets', value: st.unacked },
      { path: 'sensors.mcu.responding', value: !silent },
    ];
    if (live.stormTrips !== null) {
      values.push({ path: 'sensors.mcu.inputStormTrips', value: live.stormTrips });
    }
    if (last) {
      values.push({ path: 'sensors.mcu.lastResetCause', value: last.cause });
      values.push({ path: 'sensors.mcu.lastResetTime', value: new Date(last.ts).toISOString() });
    }
    return values;
  }

  function skPublish(extra = []) {
    sendDelta({ updates: [{ values: [...skValues(), ...extra] }] });
  }

  function resetNotification() {
    const last = st.events[st.events.length - 1];
    return {
      path: 'notifications.sensorN2k.mcuReset',
      value: st.unacked > 0
        ? { state: 'alarm', method: ['visual', 'sound'],
            message: `Sensor MCU reset by ${last ? last.cause : 'watchdog'} ` +
                     `(${st.unacked} unacknowledged, ${st.totalWatchdog} watchdog resets total)` }
        : { state: 'normal', message: 'No unacknowledged MCU resets' },
    };
  }

  function silentNotification() {
    return {
      path: 'notifications.sensorN2k.mcuSilent',
      value: silent
        ? { state: 'alarm', method: ['visual', 'sound'],
            message: 'Sensor MCU is not responding — no engine, bilge or temperature data' }
        : { state: 'normal', message: 'Sensor MCU responding' },
    };
  }

  function recordBoot(causeMask, bootId) {
    const alarming = !!(causeMask & CAUSE_ALARMING);
    st.events.push({ ts: now(), causeMask, cause: causeNames(causeMask), bootId, alarming });
    if (st.events.length > MAX_EVENTS) st.events.splice(0, st.events.length - MAX_EVENTS);
    if (causeMask & CAUSE_WATCHDOG) st.totalWatchdog++;
    if (alarming) st.unacked++;
    st.lastBootId = bootId;
    persist();
    console.warn(`[MCU] boot detected: cause=${causeNames(causeMask)} bootId=${bootId} ` +
                 `watchdogResets=${st.totalWatchdog} unacked=${st.unacked}`);
    skPublish([resetNotification()]);
  }

  /* 'D' frame (DIAG_CAN_ID): liveness + uptime. */
  function onDiag(d) {
    lastDiagAt = now();
    const uptimeS = d[3] | (d[4] << 8);
    /* uptime is 16-bit and wraps every ~18 h — only a drop from a small
     * value is a reset, a drop from near 65535 is just the wrap. */
    if (lastUptimeS !== null && uptimeS < lastUptimeS && lastUptimeS < 60000) {
      uptimeDropped = true;
    }
    lastUptimeS = uptimeS;
    if (silent) {
      silent = false;
      silentSince = null;
      console.warn('[MCU] diagnostics resumed');
      skPublish([silentNotification()]);
      push();
    }
  }

  /* 'E' frame (DIAG2_CAN_ID) bytes 4..7: cause, boot id, wdt count, storms. */
  function onDiag2(d) {
    lastDiagAt = now();
    const causeMask = d[4], bootId = d[5];
    /* boot id starts at 1 — 0 means firmware predating the watchdog, which
     * pads these bytes with zeros. Liveness only; no reset tracking. */
    if (bootId === 0) return;
    live = { resetCause: causeMask, bootId, wdtSincePower: d[6], stormTrips: d[7] };

    const firstEver = st.lastBootId === null;
    if (bootId !== st.lastBootId || uptimeDropped) {
      uptimeDropped = false;
      recordBoot(causeMask, bootId);
      if (firstEver) console.log('[MCU] first boot report seen; reset log started');
    }
    push();
  }

  /* 'F' frame (DIAG3): why the PREVIOUS boot stalled (watchdog post-mortem).
   * Sent every 2 s; recorded once per boot id and attached to that boot's event. */
  const SLOT_NAMES = ['diag', 'pulse', 'slot2', 'slot3'];
  let lastStallBoot = null;
  function onDiag3(d) {
    if (live.bootId === null || lastStallBoot === live.bootId) return;
    lastStallBoot = live.bootId;
    const mask = d[1];
    if (!mask) return;
    const stall = {
      slots: SLOT_NAMES.filter((_, i) => mask & (1 << i)),
      stages: [d[2], d[3]],
      pendedOn: '0x' + (0x20000000 | (d[5] << 12) | (d[4] << 4)).toString(16),
      threadState: d[7],
      ageS: d[6],
    };
    const ev = st.events[st.events.length - 1];
    if (ev && ev.bootId === live.bootId) { ev.prevStall = stall; persist(); }
    console.warn(`[MCU] previous boot stalled: slots=${stall.slots.join(',')} ` +
                 `stages=${stall.stages.join('/')} pendedOn=${stall.pendedOn} ` +
                 `threadState=0x${stall.threadState.toString(16)} age=${stall.ageS}s`);
    skPublish([{ path: 'sensors.mcu.lastStall', value: JSON.stringify(stall) }]);
  }

  function ack() {
    st.unacked = 0;
    persist();
    skPublish([resetNotification()]);
    push();
  }

  /* Call every few seconds. */
  function tick() {
    if (!silent && now() - lastDiagAt > SILENT_MS) {
      silent = true;
      silentSince = lastDiagAt;
      console.error(`[MCU] no diagnostic frame for ${SILENT_MS / 1000}s — MCU hung or SPI link down`);
      skPublish([silentNotification()]);
      push();
    }
  }

  /* Re-assert notification state to Signal K (it forgets across restarts). */
  function republish() {
    skPublish([resetNotification(), silentNotification()]);
  }

  return { onDiag, onDiag2, onDiag3, ack, tick, republish, summary, _state: () => st };
}

module.exports = { createMcuHealth, causeNames };
