#include "watchdog.h"

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/drivers/watchdog.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/toolchain.h>
#include <string.h>

LOG_MODULE_REGISTER(wdog, LOG_LEVEL_INF);

/* Hardware timeout. Must exceed WD_CHECKIN_MAX_MS plus the feeder period. */
#define WD_HW_TIMEOUT_MS    10000U
#define WD_CHECKIN_MAX_MS    8000U
#define WD_FEED_PERIOD_MS    1000U

#define RETAINED_MAGIC 0x57444731U   /* 'WDG1' */

/* SRAM survives IWDG/pin/software resets but not power loss, so these
 * count events "since power-up"; the Linux side keeps the permanent log. */
static __noinit struct {
	uint32_t magic;
	uint8_t  boot_id;
	uint8_t  wdt_resets;
	atomic_t storm_trips;
	/* stall post-mortem, written by the feeder when it stops feeding */
	uint8_t  stall_mask;
	uint8_t  stall_stage[WD_SLOT_COUNT];
	uint8_t  stall_age_s;
	uint16_t stall_uptime_s;
	uint8_t  stall_tstate;
} s_ret;

/* previous boot's post-mortem, latched in watchdog_init() */
static struct {
	uint8_t  mask;
	uint8_t  stage[WD_SLOT_COUNT];
	uint8_t  age_s;
	uint16_t uptime_s;
	uint8_t  tstate;
} s_prev;

static volatile uint8_t s_stage[WD_SLOT_COUNT];
static k_tid_t s_tid[WD_SLOT_COUNT];

static const struct device *const s_wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int s_wdt_ch = -1;

static uint8_t s_cause;
static int64_t s_last_checkin[WD_SLOT_COUNT];
static volatile bool s_registered[WD_SLOT_COUNT];

static uint8_t map_cause(uint32_t hw)
{
	uint8_t c = 0;

	if (hw & RESET_WATCHDOG)        c |= WD_CAUSE_WATCHDOG;
	if (hw & RESET_POR)             c |= WD_CAUSE_POWER_ON;
	if (hw & RESET_PIN)             c |= WD_CAUSE_PIN;
	if (hw & RESET_SOFTWARE)        c |= WD_CAUSE_SOFTWARE;
	if (hw & RESET_BROWNOUT)        c |= WD_CAUSE_BROWNOUT;
	if (hw & RESET_CPU_LOCKUP)      c |= WD_CAUSE_LOCKUP;
	if (c == 0)                     c  = WD_CAUSE_OTHER;
	return c;
}

void watchdog_register(uint8_t slot)
{
	if (slot >= WD_SLOT_COUNT) {
		return;
	}
	s_tid[slot] = k_current_get();
	s_last_checkin[slot] = k_uptime_get();
	s_registered[slot] = true;
}

void watchdog_checkin(uint8_t slot)
{
	if (slot < WD_SLOT_COUNT) {
		s_last_checkin[slot] = k_uptime_get();
	}
}

void watchdog_stage(uint8_t slot, uint8_t stage)
{
	if (slot < WD_SLOT_COUNT) {
		s_stage[slot] = stage;
	}
}

uint8_t  watchdog_prev_stall_mask(void)       { return s_prev.mask; }
uint8_t  watchdog_prev_stage(uint8_t slot)    { return slot < WD_SLOT_COUNT ? s_prev.stage[slot] : 0; }
uint8_t  watchdog_prev_stall_age_s(void)      { return s_prev.age_s; }
uint16_t watchdog_prev_stall_uptime_s(void)   { return s_prev.uptime_s; }
uint8_t  watchdog_prev_stall_tstate(void)     { return s_prev.tstate; }

uint8_t watchdog_reset_cause(void) { return s_cause; }
uint8_t watchdog_boot_id(void)     { return s_ret.boot_id; }
uint8_t watchdog_wdt_resets(void)  { return s_ret.wdt_resets; }

void watchdog_note_storm(void)
{
	atomic_inc(&s_ret.storm_trips);
}

uint8_t watchdog_storm_trips(void)
{
	atomic_val_t n = atomic_get(&s_ret.storm_trips);

	return n > 0xFF ? 0xFF : (uint8_t)n;
}

#define FEEDER_STACK 768
K_THREAD_STACK_DEFINE(feeder_stack, FEEDER_STACK);
static struct k_thread feeder_td;

static void feeder_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (1) {
		bool healthy = true;
		int64_t now = k_uptime_get();
		uint8_t mask = 0;
		int64_t worst = 0;

		for (int i = 0; i < WD_SLOT_COUNT; i++) {
			int64_t age = now - s_last_checkin[i];

			if (s_registered[i] && age > WD_CHECKIN_MAX_MS) {
				healthy = false;
				mask |= BIT(i);
				if (age > worst) {
					worst = age;
				}
			}
		}
		if (!healthy) {
			/* Keep refreshing the snapshot while we starve the IWDG so it
			 * holds the state right up to the reset. */
			s_ret.stall_mask = mask;
			for (int i = 0; i < WD_SLOT_COUNT; i++) {
				s_ret.stall_stage[i] = s_stage[i];
			}
			/* Debug: where is the first stalled thread blocked? Slots 2/3
			 * carry the wait-object address (>>4) instead of a stage. */
			for (int i = 0; i < WD_SLOT_COUNT; i++) {
				if ((mask & BIT(i)) && s_tid[i] != NULL) {
					uintptr_t po = (uintptr_t)s_tid[i]->base.pended_on;

					s_ret.stall_tstate = s_tid[i]->base.thread_state;
					s_ret.stall_stage[2] = (uint8_t)((po >> 4) & 0xFF);
					s_ret.stall_stage[3] = (uint8_t)((po >> 12) & 0xFF);
					break;
				}
			}
			s_ret.stall_age_s = (uint8_t)MIN(worst / 1000, 255);
			s_ret.stall_uptime_s = (uint16_t)(now / 1000);
		}
		/* Stop feeding the moment any registered thread stalls; the IWDG
		 * then resets the MCU within WD_HW_TIMEOUT_MS. */
		if (healthy) {
			wdt_feed(s_wdt, s_wdt_ch);
		}
		k_msleep(WD_FEED_PERIOD_MS);
	}
}

void watchdog_init(void)
{
	uint32_t hw = 0;

	hwinfo_get_reset_cause(&hw);
	hwinfo_clear_reset_cause();
	s_cause = map_cause(hw);

	if (s_ret.magic == RETAINED_MAGIC) {
		s_prev.mask     = s_ret.stall_mask;
		memcpy(s_prev.stage, s_ret.stall_stage, sizeof(s_prev.stage));
		s_prev.age_s    = s_ret.stall_age_s;
		s_prev.uptime_s = s_ret.stall_uptime_s;
		s_prev.tstate   = s_ret.stall_tstate;
	}
	s_ret.stall_mask = 0;
	s_ret.stall_age_s = 0;
	s_ret.stall_uptime_s = 0;
	s_ret.stall_tstate = 0;
	memset(s_ret.stall_stage, 0, sizeof(s_ret.stall_stage));

	if (s_ret.magic != RETAINED_MAGIC) {
		s_ret.magic       = RETAINED_MAGIC;
		s_ret.boot_id     = 0;
		s_ret.wdt_resets  = 0;
		atomic_set(&s_ret.storm_trips, 0);
	}
	s_ret.boot_id++;
	if ((s_cause & WD_CAUSE_WATCHDOG) && s_ret.wdt_resets < 0xFF) {
		s_ret.wdt_resets++;
	}

	LOG_WRN("boot #%u cause=0x%02x (hw=0x%x) wdt_resets=%u storm_trips=%u",
		s_ret.boot_id, s_cause, hw, s_ret.wdt_resets,
		watchdog_storm_trips());

	if (!device_is_ready(s_wdt)) {
		LOG_ERR("watchdog device not ready — running UNPROTECTED");
		return;
	}

	struct wdt_timeout_cfg cfg = {
		.window = { .min = 0, .max = WD_HW_TIMEOUT_MS },
		.flags  = WDT_FLAG_RESET_SOC,
	};

	s_wdt_ch = wdt_install_timeout(s_wdt, &cfg);
	if (s_wdt_ch < 0) {
		LOG_ERR("wdt_install_timeout failed: %d — UNPROTECTED", s_wdt_ch);
		return;
	}
	if (wdt_setup(s_wdt, WDT_OPT_PAUSE_HALTED_BY_DBG) < 0) {
		LOG_ERR("wdt_setup failed — UNPROTECTED");
		return;
	}

	k_thread_create(&feeder_td, feeder_stack, FEEDER_STACK,
			feeder_thread, NULL, NULL, NULL,
			K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_thread_name_set(&feeder_td, "wdog");
}
