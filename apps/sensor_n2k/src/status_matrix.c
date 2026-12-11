/*
 * status_matrix.c — continuous status display on the UNO Q's 8x13 LED matrix.
 *
 * The matrix is a charlieplexed array on PF0..PF10 (104 LEDs). One LED is lit
 * at a time from a timer interrupt; only the lit LEDs are scanned, so a busy
 * frame still looks bright. The pin pairs are the board's own (copied from
 * ArduinoCore-zephyr loader/matrix.inc).
 *
 * Layout (row, col of each 3x3 block's top-left corner):
 *
 *      CAN (0,0)   LINK (0,4)  NET (0,8)     (0,12) heartbeat
 *      SENS (4,0)  ALRM (4,4)  HLTH (4,8)
 *
 * Block states:  centre dot = unknown/unused,  solid 3x3 = OK,
 *                ring = attention,  flashing solid = error.
 *
 *   CAN   N2K bus: solid when our address claim is ACKed and the bus is error
 *         active; ring when unconfirmed/quiet/warning; flash on passive,
 *         bus-off or stopped.
 *   LINK  Linux host: solid when the SPI link is up and Signal K is running;
 *         ring when SPI is up but Signal K is not; flash when SPI is dead.
 *   NET   Wi-Fi / Tailscale as reported by the host (netwatch): solid when
 *         gateway, internet and Tailscale are all good; ring when partly;
 *         flash when the link is down; dot when the host has not reported.
 *   SENS  1-Wire: solid when every enabled slot reads; ring when only some
 *         do; flash when none do; dot when no slot is enabled.
 *   ALRM  flashes while the host is signalling an alarm, otherwise solid.
 *   HLTH  ring if the MCU has seen a watchdog reset, input-storm trip or
 *         dropped frames since power-up, otherwise solid.
 */

#include "status_matrix.h"

#include "alarm_io.h"
#include "n2k.h"
#include "onewire.h"
#include "spi_bridge.h"
#include "watchdog.h"

#include <string.h>

#include <soc.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(status_matrix, LOG_LEVEL_INF);

#define MATRIX_ROWS   8
#define MATRIX_COLS   13
#define MATRIX_LEDS   104
#define MATRIX_PINS   0x7FFU            /* PF0..PF10 */
#define SCAN_PERIOD_US 40U

/* Flip if the board is mounted the other way up. */
#define MATRIX_FLIP_X 0
#define MATRIX_FLIP_Y 0

static const uint8_t pins[MATRIX_LEDS][2] = {
	{0,1}, {1,0}, {0,2}, {2,0}, {1,2}, {2,1}, {0,3}, {3,0},
	{1,3}, {3,1}, {2,3}, {3,2}, {0,4}, {4,0}, {1,4}, {4,1},
	{2,4}, {4,2}, {3,4}, {4,3}, {0,5}, {5,0}, {1,5}, {5,1},
	{2,5}, {5,2}, {3,5}, {5,3}, {4,5}, {5,4}, {0,6}, {6,0},
	{1,6}, {6,1}, {2,6}, {6,2}, {3,6}, {6,3}, {4,6}, {6,4},
	{5,6}, {6,5}, {0,7}, {7,0}, {1,7}, {7,1}, {2,7}, {7,2},
	{3,7}, {7,3}, {4,7}, {7,4}, {5,7}, {7,5}, {6,7}, {7,6},
	{0,8}, {8,0}, {1,8}, {8,1}, {2,8}, {8,2}, {3,8}, {8,3},
	{4,8}, {8,4}, {5,8}, {8,5}, {6,8}, {8,6}, {7,8}, {8,7},
	{0,9}, {9,0}, {1,9}, {9,1}, {2,9}, {9,2}, {3,9}, {9,3},
	{4,9}, {9,4}, {5,9}, {9,5}, {6,9}, {9,6}, {7,9}, {9,7},
	{8,9}, {9,8}, {0,10}, {10,0}, {1,10}, {10,1}, {2,10}, {10,2},
	{3,10}, {10,3}, {4,10}, {10,4}, {5,10}, {10,5}, {6,10}, {10,6},
};

#define MATRIX_TIMER DT_NODELABEL(counter_matrix)

/* Scan lists: the ISR walks lit[active][0..nlit[active]-1]. */
static volatile uint8_t lit[2][MATRIX_LEDS];
static volatile uint8_t nlit[2];
static volatile uint8_t active_list;

static void scan_isr(const struct device *dev, void *user_data)
{
	static uint8_t pos;
	const uint8_t a = active_list;
	const uint8_t n = nlit[a];

	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	GPIOF->MODER &= ~(0x3FFFFFU);      /* all matrix pins high-Z */
	if (n == 0U) {
		return;
	}
	if (pos >= n) {
		pos = 0U;
	}
	const uint8_t idx = lit[a][pos++];
	const uint32_t p0 = pins[idx][0];
	const uint32_t p1 = pins[idx][1];

	GPIOF->BSRR = (1UL << p0) | (1UL << (p1 + 16U));
	GPIOF->MODER |= (1UL << (p0 << 1)) | (1UL << (p1 << 1));
}

/* ---- frame composition ------------------------------------------------ */

static uint8_t px[MATRIX_ROWS][MATRIX_COLS];

static void px_set(int r, int c)
{
	if (r < 0 || r >= MATRIX_ROWS || c < 0 || c >= MATRIX_COLS) {
		return;
	}
	px[r][c] = 1;
}

enum blk_state { ST_UNKNOWN, ST_OK, ST_ATTN, ST_ERR };

static void draw_block(int r0, int c0, enum blk_state s, bool flash_on)
{
	switch (s) {
	case ST_UNKNOWN:
		px_set(r0 + 1, c0 + 1);
		break;
	case ST_OK:
		for (int r = 0; r < 3; r++) {
			for (int c = 0; c < 3; c++) {
				px_set(r0 + r, c0 + c);
			}
		}
		break;
	case ST_ATTN:
		for (int r = 0; r < 3; r++) {
			for (int c = 0; c < 3; c++) {
				if (r != 1 || c != 1) {
					px_set(r0 + r, c0 + c);
				}
			}
		}
		break;
	case ST_ERR:
		if (flash_on) {
			draw_block(r0, c0, ST_OK, true);
		}
		break;
	}
}

static void publish_frame(void)
{
	const uint8_t inactive = active_list ^ 1U;
	uint8_t n = 0;

	for (int r = 0; r < MATRIX_ROWS; r++) {
		for (int c = 0; c < MATRIX_COLS; c++) {
			if (!px[r][c]) {
				continue;
			}
			const int rr = MATRIX_FLIP_Y ? (MATRIX_ROWS - 1 - r) : r;
			const int cc = MATRIX_FLIP_X ? (MATRIX_COLS - 1 - c) : c;

			lit[inactive][n++] = (uint8_t)(rr * MATRIX_COLS + cc);
		}
	}
	nlit[inactive] = n;
	active_list = inactive;
	memset(px, 0, sizeof(px));
}

/* ---- status inputs ---------------------------------------------------- */

#define HOST_GATEWAY   BIT(0)
#define HOST_INTERNET  BIT(1)
#define HOST_TAILSCALE BIT(2)
#define HOST_SIGNALK   BIT(3)
#define HOST_OUTAGE    BIT(4)
#define HOST_STALE_MS  30000

static volatile uint8_t host_flags;
static volatile int64_t host_at_ms = -100000;
static volatile bool booting = true;

void status_matrix_set_host(uint8_t flags)
{
	host_flags = flags;
	host_at_ms = k_uptime_get();
}

void status_matrix_set_boot(bool boot)
{
	booting = boot;
}

static enum blk_state state_can(void)
{
	static uint16_t last_rx;
	static int64_t last_rx_change_ms;
	const uint8_t cs = spi_bridge_can_state();
	const uint16_t rx = spi_bridge_rx_count();
	const int64_t now = k_uptime_get();

	if (rx != last_rx) {
		last_rx = rx;
		last_rx_change_ms = now;
	}
	if (cs >= 2U) {
		return ST_ERR;                  /* passive, bus-off, stopped */
	}
	if (cs == 1U || !n2k_sa_confirmed() || (now - last_rx_change_ms) > 30000) {
		return ST_ATTN;
	}
	return ST_OK;
}

static enum blk_state state_link(void)
{
	if (!spi_bridge_host_alive()) {
		return ST_ERR;
	}
	return (host_flags & HOST_SIGNALK) &&
	       (k_uptime_get() - host_at_ms) < HOST_STALE_MS ? ST_OK : ST_ATTN;
}

static enum blk_state state_net(void)
{
	if ((k_uptime_get() - host_at_ms) >= HOST_STALE_MS) {
		return ST_UNKNOWN;
	}
	const uint8_t f = host_flags;

	if ((f & HOST_OUTAGE) || !(f & HOST_GATEWAY)) {
		return ST_ERR;
	}
	return ((f & HOST_INTERNET) && (f & HOST_TAILSCALE)) ? ST_OK : ST_ATTN;
}

static enum blk_state state_sens(void)
{
	uint8_t en, ok;

	onewire_health(&en, &ok);
	if (en == 0U) {
		return ST_UNKNOWN;
	}
	if (ok >= en) {
		return ST_OK;
	}
	return ok > 0U ? ST_ATTN : ST_ERR;
}

static enum blk_state state_alrm(void)
{
	return alarm_io_alarm_active() ? ST_ERR : ST_OK;
}

static enum blk_state state_hlth(void)
{
	if (watchdog_wdt_resets() || watchdog_storm_trips() || spi_bridge_drop_count()) {
		return ST_ATTN;
	}
	return ST_OK;
}

/* ---- composer thread -------------------------------------------------- */

#define TICK_MS 250

K_THREAD_STACK_DEFINE(matrix_stack, 1024);
static struct k_thread matrix_td;

static void matrix_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	/* Power-on sweep: confirms every column lights and shows orientation. */
	for (int col = 0; col < MATRIX_COLS; col++) {
		for (int r = 0; r < MATRIX_ROWS; r++) {
			px_set(r, col);
		}
		publish_frame();
		k_msleep(90);
	}

	uint32_t tick = 0;

	while (1) {
		const bool flash_on = (tick & 1U) != 0U;

		if (booting) {
			/* One column sweeping left to right until startup finishes. */
			const int col = (int)(tick % MATRIX_COLS);

			for (int r = 0; r < MATRIX_ROWS; r++) {
				px_set(r, col);
			}
		} else {
			draw_block(0, 0, state_can(),  flash_on);
			draw_block(0, 4, state_link(), flash_on);
			draw_block(0, 8, state_net(),  flash_on);
			draw_block(4, 0, state_sens(), flash_on);
			draw_block(4, 4, state_alrm(), flash_on);
			draw_block(4, 8, state_hlth(), flash_on);
			if ((tick & 3U) < 2U) {
				px_set(0, 12);              /* heartbeat, 1 Hz */
			}
		}
		publish_frame();
		tick++;
		k_msleep(TICK_MS);
	}
}

static bool timer_running;

void status_matrix_pause(bool pause)
{
	const struct device *const timer = DEVICE_DT_GET(MATRIX_TIMER);

	if (!timer_running) {
		return;
	}
	if (pause) {
		counter_stop(timer);
		GPIOF->MODER &= ~(0x3FFFFFU);
	} else {
		counter_start(timer);
	}
}

int status_matrix_init(void)
{
	const struct device *const timer = DEVICE_DT_GET(MATRIX_TIMER);
	struct counter_top_cfg top = {0};

	if (!device_is_ready(timer)) {
		LOG_ERR("matrix timer not ready");
		return -ENODEV;
	}

	GPIOF->BSRR = MATRIX_PINS << 16;     /* outputs, when enabled, start low */
	GPIOF->MODER &= ~(0x3FFFFFU);

	top.ticks = counter_us_to_ticks(timer, SCAN_PERIOD_US);
	top.callback = scan_isr;
	top.flags = 0;
	if (counter_set_top_value(timer, &top) != 0 || counter_start(timer) != 0) {
		LOG_ERR("matrix timer start failed");
		return -EIO;
	}

	timer_running = true;
	k_thread_create(&matrix_td, matrix_stack, K_THREAD_STACK_SIZEOF(matrix_stack),
			matrix_thread, NULL, NULL, NULL, 12, 0, K_NO_WAIT);
	k_thread_name_set(&matrix_td, "matrix");
	LOG_INF("status matrix running");
	return 0;
}
