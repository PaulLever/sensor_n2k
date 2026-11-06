#include "n2k.h"
#include "sensor_config.h"
#include "spi_bridge.h"

#include <errno.h>
#include <string.h>
#include <zephyr/drivers/can.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include "led.h"

LOG_MODULE_REGISTER(n2k, LOG_LEVEL_INF);

static K_SEM_DEFINE(claim_tx_sem, 0, 1);

/*
 * NMEA 2000 / J1939 CAN ID layout (29-bit extended frame):
 *
 *   Bits 28-26  Priority  (3 bits)
 *   Bit  25     Reserved  (0)
 *   Bit  24     Data Page (DP)
 *   Bits 23-16  PDU Format (PF)
 *   Bits 15-8   PDU Specific / Group Extension (PS/GE)
 *   Bits 7-0    Source Address (SA)
 *
 * For PDU2 (broadcast, PF ≥ 240) PGNs the full PGN is (DP<<16)|(PF<<8)|GE.
 */
uint32_t n2k_can_id(uint32_t pgn, uint8_t priority, uint8_t src)
{
	uint8_t dp = (pgn >> 16) & 0x01U;
	uint8_t pf = (pgn >> 8)  & 0xFFU;
	uint8_t ge = pgn          & 0xFFU;

	return (uint32_t)(priority & 0x7U) << 26 |
	       (uint32_t)dp                << 24 |
	       (uint32_t)pf                << 16 |
	       (uint32_t)ge                <<  8 |
	       src;
}

int n2k_init(const struct device *can_dev, bool loopback)
{
	int ret;

	if (!device_is_ready(can_dev)) {
		LOG_ERR("CAN device not ready");
		return -ENODEV;
	}

	if (loopback) {
		ret = can_set_mode(can_dev, CAN_MODE_LOOPBACK);
		if (ret != 0) {
			led3r_set(1);
			LOG_ERR("Failed to set Loopback Mode: %d", ret);
			return ret;
		}
	} else {
		/* Stop the controller before altering hardware timing engines */
		can_stop(can_dev);

		/* 1. Calculate precise NMEA 2000 timings: 250,000 bps at 87.5% sample point */
		struct can_timing timing;
		int ret = can_calc_timing(can_dev, &timing, 250000, 875);
		if (ret < 0) {
			led3r_set(1);
			LOG_ERR("Failed to set timing calculation: %d", ret);
			return -1;
		}
		/* ret = sample-point deviation in ‰ from 875‰ (0 = exact match).
		 * Hardware TSEG1 = prop_seg + phase_seg1. */
		LOG_INF("CAN timing: sp_dev=%d‰ BRP=%u prop=%u phase1=%u phase2=%u SJW=%u",
			ret, timing.prescaler, timing.prop_seg,
			timing.phase_seg1, timing.phase_seg2, timing.sjw);
		/* 2. Commit the calculated timing to the Bosch hardware registers */
		ret = can_set_timing(can_dev, &timing);
		if (ret != 0) {
			led3r_set(1);
			LOG_ERR("Failed to set timing: %d", ret);
			return -1;
		}
	}

	ret = can_start(can_dev);
	if (ret != 0 && ret != -EALREADY) {
		LOG_ERR("Failed to start CAN: %d", ret);
		return ret;
	}
	/* let the can HW settle in */
	k_msleep(100);
	
	LOG_INF("N2K CAN ready, SA=0x%02X", N2K_SRC_ADDR);
	return 0;
}

/*
 * PGN 130312 – Temperature (8 bytes)
 *
 * Byte 0   : SID
 * Byte 1   : Temperature Instance
 * Byte 2   : Temperature Source
 * Bytes 3-4: Actual Temperature  uint16-LE, 0.01 K/bit  (max ~382 °C)
 * Bytes 5-6: Set Temperature     uint16-LE, 0.01 K/bit  (0xFFFF = n/a)
 * Byte 7   : Reserved (0xFF)
 */
int n2k_send_temp(const struct device *can_dev,
		  uint8_t instance, uint8_t source, float temp_k)
{
	struct can_frame frame = {0};
	uint16_t raw;

	/* Clamp to representable range */
	if (temp_k > 655.35f) {
		temp_k = 655.35f;
	}
	raw = (uint16_t)(temp_k * 100.0f);

	frame.id    = n2k_can_id(N2K_PGN_TEMP, N2K_PRIORITY, n2k_sa_get());
	frame.flags = CAN_FRAME_IDE;
	frame.dlc   = 8;
	frame.data[0] = 0;        /* SID */
	frame.data[1] = instance;
	frame.data[2] = source;
	frame.data[3] = raw & 0xFFU;
	frame.data[4] = (raw >> 8) & 0xFFU;
	frame.data[5] = 0xFFU;    /* Set Temp N/A */
	frame.data[6] = 0xFFU;
	frame.data[7] = 0xFFU;

	return n2k_can_send(can_dev, &frame, K_MSEC(100));
}

/*
 * PGN 130316 – Temperature, Extended Range (8 bytes)
 *
 * Byte 0   : SID
 * Byte 1   : Temperature Instance
 * Byte 2   : Temperature Source
 * Bytes 3-5: Actual Temperature  uint24-LE, 0.001 K/bit (max ~16 777 K)
 * Bytes 6-7: Set Temperature     uint16-LE, 0.001 K/bit (0xFFFF = n/a)
 */
int n2k_send_temp_ext(const struct device *can_dev,
		      uint8_t instance, uint8_t source, float temp_k)
{
	struct can_frame frame = {0};
	uint32_t raw = (uint32_t)(temp_k * 1000.0f);

	frame.id    = n2k_can_id(N2K_PGN_TEMP_EXT, N2K_PRIORITY, n2k_sa_get());
	frame.flags = CAN_FRAME_IDE;
	frame.dlc   = 8;
	frame.data[0] = 0;        /* SID */
	frame.data[1] = instance;
	frame.data[2] = source;
	frame.data[3] = raw        & 0xFFU;
	frame.data[4] = (raw >> 8) & 0xFFU;
	frame.data[5] = (raw >> 16) & 0xFFU;
	frame.data[6] = 0xFFU;    /* Set Temp N/A */
	frame.data[7] = 0xFFU;

	return n2k_can_send(can_dev, &frame, K_MSEC(100));
}

/* ------------------------------------------------------------------ */
/* ISO 11783-5 address claiming and management                         */
/* ------------------------------------------------------------------ */

static uint8_t        g_sa   = N2K_SRC_ADDR;
static const uint64_t g_name = N2K_NAME;
static const struct device *s_can;

/*
 * Set once the claimed SA has actually been ACKed on the wire by the CAN
 * hardware. On a bus with no other node present, ACK can never arrive (CAN
 * requires at least one other transceiver to assert it) — that is a normal,
 * expected condition (bench test, boat wiring not yet connected), not a
 * fault. n2k_negotiate_address() stops waiting for it after a bounded
 * number of attempts and lets the rest of the system start up regardless;
 * mgmt_fn() then periodically retries in the background (see
 * N2K_CLAIM_RECHECK_INTERVAL_MS) so the claim gets properly confirmed the
 * moment a real device shows up on the bus.
 */
static volatile bool s_claim_confirmed;

/*
 * How many consecutive no-ACK claim attempts to make at startup before
 * giving up on hardware confirmation and letting the rest of the system
 * (sensor threads, SPI bridge RX) start anyway. At ~1.25 s/attempt this is
 * roughly a 6 s startup delay on an empty bus — long enough to rule out a
 * transient bus-busy condition, short enough not to hang the device.
 */
#define N2K_CLAIM_MAX_UNCONFIRMED_ATTEMPTS  5

/*
 * Once running unconfirmed, how often mgmt_fn() retries the claim in the
 * background so a device that appears later on the bus gets a proper,
 * ACKed claim without needing a reboot.
 */
#define N2K_CLAIM_RECHECK_INTERVAL_MS       30000

/*
 * PDU1 CAN ID (PF < 240, addressed frame): PS byte carries destination.
 * Used for PGN 59904 and PGN 60928, both of which are PDU1 PGNs.
 */
static uint32_t pdu1_id(uint8_t pf, uint8_t dst, uint8_t sa)
{
	uint32_t id = (uint32_t)(N2K_PRIORITY & 0x7U) << 26 |
	       (uint32_t)pf                    << 16 |
	       (uint32_t)dst                   <<  8 |
	       sa;
	return id & 0x1FFFFFFFU; /* Strict mask to ensure clean Zephyr FDCAN register writing */
}

/*
 * TX callback: fired by the CAN driver when the hardware finishes (or aborts)
 * the claim frame. We record the error but never gate the 250ms conflict
 * window on it — the window starts at transmission time per ISO 11783-5 §9.4.
 */
static volatile int claim_tx_err;

static void claim_tx_cb(const struct device *dev, int error, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	claim_tx_err = error;
	k_sem_give(&claim_tx_sem);
}

/*
 * Build and queue PGN 60928 for broadcast with the current g_sa / g_name.
 * Returns 0 if the frame was accepted by the CAN controller, negative errno
 * if the controller rejected it immediately (bus-off, no mailbox within 100ms).
 *
 * The caller MUST start the 250ms conflict window immediately after this
 * returns 0 — do NOT wait for the TX callback first.
 */
static int claim_send(void)
{
	struct can_frame f = {0};

	f.id    = pdu1_id(0xEEU, N2K_ADDR_GLOBAL, g_sa);
	f.flags = CAN_FRAME_IDE;
	f.dlc   = 8;
	for (int i = 0; i < 8; i++) {
		f.data[i] = (uint8_t)(g_name >> (i * 8));
	}

	k_sem_reset(&claim_tx_sem);
	claim_tx_err = 0;

	/*
	 * 100 ms mailbox timeout: on a healthy 250 kbit/s bus a frame takes
	 * ~0.3 ms; 100 ms is ample even under heavy load.  If we wait longer
	 * we push the 250ms conflict window dangerously late.
	 */
	return can_send(s_can, &f, K_MSEC(100), claim_tx_cb, NULL);
}

/*
 * ISO 11783-5 §9.3 — Cannot Claim Address.
 * Sent when all 253 unicast SAs are exhausted.  Uses SA=0xFE (NULL address)
 * so other devices know we exist but have no usable address.
 */
static void cannot_claim_send(void)
{
	struct can_frame f = {0};

	f.id    = pdu1_id(0xEEU, N2K_ADDR_GLOBAL, N2K_ADDR_NULL);
	f.flags = CAN_FRAME_IDE;
	f.dlc   = 8;
	for (int i = 0; i < 8; i++) {
		f.data[i] = (uint8_t)(g_name >> (i * 8));
	}
	n2k_can_send(s_can, &f, K_MSEC(100));
}

/*
 * Compare an incoming PGN 60928 against our current SA and NAME.
 * Returns true if we lost the address (g_sa advanced to the next candidate).
 * Returns false if we won or the frame is for a different SA.
 */
static bool conflict_check(const struct can_frame *rx)
{
	if ((rx->id & 0xFFU) != g_sa) {
		return false;   /* different address — not our conflict */
	}

	uint64_t rx_name = 0;

	for (int i = 0; i < 8; i++) {
		rx_name |= (uint64_t)rx->data[i] << (i * 8);
	}
	if (rx_name == g_name) {
		return false;   /* our own frame reflected back */
	}
	if (rx_name < g_name) {
		/* Lower NAME wins (ISO 11783-5 §9.4.2); we must yield. */
		g_sa = (g_sa < 0xFDU) ? (uint8_t)(g_sa + 1U) : N2K_ADDR_NULL;
		return true;
	}
	/* Our NAME is lower — we hold the address; other device must yield. */
	return false;
}

/* CAN filters: PGN 60928 (PF=0xEE) and PGN 59904 (PF=0xEA), DP=0. */
static const struct can_filter claim_filt = {
	.flags = CAN_FILTER_IDE,
	.id    = 0x00EE0000UL,
	.mask  = 0x01FF0000UL,
};
static const struct can_filter req_filt = {
	.flags = CAN_FILTER_IDE,
	.id    = 0x00EA0000UL,
	.mask  = 0x01FF0000UL,
};

CAN_MSGQ_DEFINE(n2k_mgmt_q, 16);

#define MGMT_STACK_SIZE  1024   /* enlarged for fast-packet payload on stack */
#define MGMT_PRIO           4

K_THREAD_STACK_DEFINE(n2k_mgmt_stack, MGMT_STACK_SIZE);
static struct k_thread n2k_mgmt_td;

/*
 * Periodic background device-discovery poll — deliberately slow (this is
 * not needed for normal operation, mgmt_fn() above already answers any
 * ISO Request addressed to us, and every device's own address-claim
 * handling is fully event-driven). Exists only to catch devices that were
 * already up and settled on the bus before this node started listening
 * (e.g. a passive instrument display that only transmits its own Address
 * Claim at its own power-on). See n2k_discover_devices() below for the
 * on-demand trigger (CFG_PARAM_DISCOVER_DEVICES, from the bus-monitor
 * webapp's "Discover Devices" button via sensor_config.c) for whenever a
 * several-minute wait isn't wanted.
 */
#define DISCOVER_INTERVAL   K_MINUTES(3)
#define DISCOVER_STACK_SIZE 768

K_THREAD_STACK_DEFINE(discover_stack, DISCOVER_STACK_SIZE);
static struct k_thread discover_td;
static void discover_fn(void *a, void *b, void *c);

/* ------------------------------------------------------------------ */
/* PGN 126996 – Product Information (NMEA 2000 Fast Packet)            */
/* ------------------------------------------------------------------ */

/*
 * Fast Packet layout (ISO 11783-3 / NMEA 2000):
 *   Frame 0  — byte[0]: (seq<<5)|0x00  byte[1]: total_bytes  bytes[2-7]: payload[0..5]
 *   Frame N  — byte[0]: (seq<<5)|N     bytes[1-7]: payload[6+(N-1)*7 .. +7]
 *
 * PGN 126996 payload = 134 bytes → 1 first frame + 19 continuation = 20 frames total.
 */
static uint8_t s_fp_seq; /* 3-bit rolling sequence tag, incremented per message */

static void product_info_send(void)
{
	uint8_t payload[134];

	memset(payload, 0xFF, sizeof(payload));

	/* NMEA 2000 Database Version (uint16 LE) */
	payload[0] = (uint8_t)(N2K_PROD_DB_VERSION & 0xFFU);
	payload[1] = (uint8_t)(N2K_PROD_DB_VERSION >> 8);

	/* Manufacturer Product Code (uint16 LE) */
	payload[2] = (uint8_t)(N2K_PROD_CODE & 0xFFU);
	payload[3] = (uint8_t)(N2K_PROD_CODE >> 8);

	/* String fields — copy into 32-byte slots; unused bytes remain 0xFF */
	const char *s;
	size_t      n;

	s = N2K_PROD_MODEL_ID;
	n = strlen(s);
	memcpy(&payload[4],   s, MIN(n, 32U));   /* Model ID            */

	s = N2K_PROD_SW_CODE;
	n = strlen(s);
	memcpy(&payload[36],  s, MIN(n, 32U));   /* Software Version    */

	s = N2K_PROD_MODEL_VER;
	n = strlen(s);
	memcpy(&payload[68],  s, MIN(n, 32U));   /* Model Version       */

	s = N2K_PROD_SERIAL_CODE;
	n = strlen(s);
	memcpy(&payload[100], s, MIN(n, 32U));   /* Serial Code         */

	payload[132] = N2K_PROD_CERT_LEVEL;
	payload[133] = N2K_PROD_LOAD_EQ;

	uint32_t can_id = n2k_can_id(N2K_PGN_PRODUCT_INFO, N2K_PRIORITY, g_sa);
	uint8_t  seq    = s_fp_seq & 0x07U;
	s_fp_seq = (uint8_t)((s_fp_seq + 1U) & 0x07U);

	struct can_frame f = {0};
	f.id    = can_id;
	f.flags = CAN_FRAME_IDE;
	f.dlc   = 8;

	/* Frame 0: sequence tag, total byte count, first 6 payload bytes */
	f.data[0] = (uint8_t)((seq << 5) | 0x00U);
	f.data[1] = (uint8_t)sizeof(payload);
	memcpy(&f.data[2], payload, 6);
	n2k_can_send(s_can, &f, K_MSEC(100));

	/* Continuation frames: 7 payload bytes each */
	size_t  offset = 6;
	uint8_t fn     = 1;

	while (offset < sizeof(payload)) {
		size_t chunk = MIN(7U, sizeof(payload) - offset);

		f.data[0] = (uint8_t)((seq << 5) | fn);
		memcpy(&f.data[1], &payload[offset], chunk);
		if (chunk < 7U) {
			memset(&f.data[1 + chunk], 0xFFU, 7U - chunk);
		}
		n2k_can_send(s_can, &f, K_MSEC(100));
		offset += chunk;
		fn++;
	}

	LOG_INF("N2K: sent PGN 126996 product info (%u frames)", fn);
}

static void claim_recheck(void);

/*
 * Background thread: responds to ISO Requests (PGN 59904) and handles
 * address conflicts that arise after the startup claim window. Also, while
 * the startup claim never got ACKed (empty bus — see n2k_negotiate_address()
 * and N2K_CLAIM_MAX_UNCONFIRMED_ATTEMPTS), periodically re-attempts the
 * claim so a device that shows up later on the bus gets a proper ACKed
 * claim without needing a reboot.
 */
static void mgmt_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);
	struct can_frame rx;

	while (1) {
		k_timeout_t wait = s_claim_confirmed
			? K_FOREVER
			: K_MSEC(N2K_CLAIM_RECHECK_INTERVAL_MS);

		if (k_msgq_get(&n2k_mgmt_q, &rx, wait) != 0) {
			/* Timed out — only possible while unconfirmed. Bus was
			 * silent for the whole interval; try the claim again in
			 * case a device has appeared since. */
			claim_recheck();
			continue;
		}
		LED4B_BLINK(1);   /* any mgmt frame (PGN 60928 or 59904) received */

		/* claim_filt/req_filt sit at lower filter indices than the
		 * catch-all (spi_bridge_attach_rx()), so M_CAN routes every
		 * Address Claim / ISO Request on the bus here first — the
		 * catch-all never sees them. Without this, bus-monitor-server.js
		 * can never learn about a device (e.g. a passive instrument
		 * display) whose only traffic is its own Address Claim. */
		spi_bridge_enqueue(&rx);

		uint8_t pf  = (uint8_t)((rx.id >> 16) & 0xFFU);
		uint8_t dst = (uint8_t)((rx.id >>  8) & 0xFFU);

		if (pf == 0xEEU) {
			/* Late address-claim conflict. */
			if (conflict_check(&rx)) {
				if (g_sa == N2K_ADDR_NULL) {
					LOG_ERR("N2K: late conflict, all addresses exhausted");
					cannot_claim_send();
				} else {
					LOG_WRN("N2K: late conflict, re-claiming SA=0x%02X", g_sa);
					claim_send();
				}
			}
		} else if (pf == 0xEAU) {
			/* ISO Request — respond only if addressed to us or global. */
			if (dst != g_sa && dst != N2K_ADDR_GLOBAL) {
				continue;
			}
			if (rx.dlc < 3) {
				continue;
			}
			uint32_t req_pgn = (uint32_t)rx.data[0]
					 | ((uint32_t)rx.data[1] <<  8)
					 | ((uint32_t)rx.data[2] << 16);
			if (req_pgn == N2K_PGN_ISO_ADDR_CLAIM) {
				/* Reply with our current claim (or Cannot Claim if g_sa==0xFE). */
				if (g_sa == N2K_ADDR_NULL) {
					cannot_claim_send();
				} else {
					claim_send();
				}
			} else if (req_pgn == N2K_PGN_PRODUCT_INFO) {
				/* Reply with PGN 126996 Product Information (fast packet). */
				if (g_sa != N2K_ADDR_NULL) {
					product_info_send();
				}
			}
		}
	}
}

/*
 * Recover the CAN controller from bus-off and restart it.
 * Waits up to `recovery_ms` for the hardware recovery sequence.
 */
static void busoff_recover(uint32_t recovery_ms)
{
	enum can_state cs;
	can_get_state(s_can, &cs, NULL);

	if (cs == CAN_STATE_BUS_OFF) {
		/* can_recover() clears CCCR.INIT and waits for it to read back 0,
		 * but M_CAN PSR.BO takes an additional ~6 ms (128×11 bits at
		 * 250 kbit/s) to clear after INIT is released.  Wait for both. */
		int rc = can_recover(s_can, K_MSEC(recovery_ms));
		if (rc != 0) {
			LOG_WRN("N2K: can_recover timed out (%d), proceeding", rc);
		}
		/* Let hardware finish the 128×11 recessive-bit sequence so
		 * PSR.BO clears before we read state or send the next frame. */
		k_msleep(15);
	} else {
		/* Error-passive with pending TX: stop cancels it, start resets
		 * the controller state (note: TEC is preserved across stop/start). */
		can_stop(s_can);
		k_msleep(15);
	}
	can_start(s_can);

	struct can_bus_err_cnt err_cnt;
	can_get_state(s_can, &cs, &err_cnt);
	LOG_INF("N2K: recovery complete, state=%d, err TX=%d,RX=%d",
		cs, err_cnt.tx_err_cnt, err_cnt.rx_err_cnt);
}

/*
 * Single lightweight re-claim attempt, called from mgmt_fn() every
 * N2K_CLAIM_RECHECK_INTERVAL_MS while s_claim_confirmed is false. Unlike
 * n2k_negotiate_address()'s startup loop this doesn't run the 250 ms
 * conflict window or walk to a new SA on failure — the SA was already
 * uncontested at startup, so this only needs to find out whether the wire
 * will finally ACK it (i.e. whether a real device has appeared).
 */
static void claim_recheck(void)
{
	if (g_sa >= N2K_ADDR_NULL) {
		return;   /* nothing to (re)claim */
	}

	/*
	 * This device is alone on the bus, so every claim attempt fails to
	 * get an ACK. Confirmed on-device: unlike an actively-transmitting
	 * node, that failed frame does NOT free the M_CAN TX mailbox on its
	 * own afterwards — without this recovery call, claim_send() below
	 * fails immediately with -EAGAIN (no free mailbox) on every single
	 * subsequent periodic attempt, forever, and the claim can never
	 * actually get back onto the wire even after a real device shows up.
	 * busoff_recover() clears that out (same stop/start or bus-off
	 * recovery n2k_negotiate_address() already does at startup) before
	 * every attempt. Its own "recovery complete" log line is what gives
	 * visibility into these periodic retries — no separate log needed.
	 */
	busoff_recover(2000);

	int err = claim_send();
	if (err != 0) {
		return;   /* try again next interval */
	}

	int tx_result = k_sem_take(&claim_tx_sem, K_MSEC(1000));
	if (tx_result == 0 && claim_tx_err == 0) {
		LOG_INF("N2K: address claim confirmed on live bus, SA=0x%02X", g_sa);
		s_claim_confirmed = true;
	}
	/* Any other outcome: still no other device out there — the next
	 * claim_recheck() will recover and retry. */
}

int n2k_negotiate_address(const struct device *can_dev)
{
	s_can = can_dev;

	/*
	 * Attach permanent receive filters before transmitting the first claim
	 * so no conflict arriving in the same 250 ms window is missed.
	 */
	int fid1 = can_add_rx_filter_msgq(can_dev, &n2k_mgmt_q, &claim_filt);
	int fid2 = can_add_rx_filter_msgq(can_dev, &n2k_mgmt_q, &req_filt);

	if (fid1 < 0 || fid2 < 0) {
		LOG_ERR("N2K: filter add failed (%d, %d)", fid1, fid2);
		return (fid1 < 0) ? fid1 : fid2;
	}

	uint8_t unconfirmed_attempts = 0;

	/* Claim loop: try successive addresses until one sticks. */
	for (;;) {
		/*
		 * ISO 11783-5 §9.3 — Cannot Claim Address.
		 * All unicast SAs exhausted; broadcast with SA=0xFE so other
		 * devices know this node exists without a usable address.
		 */
		if (g_sa >= N2K_ADDR_NULL) {
			LED3R_SET(1);
			LOG_ERR("N2K: all addresses exhausted, sending Cannot Claim");
			cannot_claim_send();
			return -EADDRINUSE;
		}

		/* Recover from bus-off before attempting TX — a failed prior
		 * send can leave FDCAN1 in bus-off which silences the RX path. */
		{
			enum can_state cs;
			if (can_get_state(s_can, &cs, NULL) == 0 &&
			    cs == CAN_STATE_BUS_OFF) {
				LOG_WRN("N2K: bus-off before claim, recovering");
				busoff_recover(2000);
				k_sleep(K_MSEC(50));
			}
		}

		LOG_INF("N2K: claiming SA=0x%02X", g_sa);

		int err = claim_send();
		if (err != 0) {
			/*
			 * Controller rejected the frame immediately (bus-off,
			 * no mailbox, etc.).  Recover and retry the same SA.
			 */
			LOG_WRN("N2K: claim enqueue failed (%d), recovering", err);
			busoff_recover(1000);
			k_sleep(K_MSEC(200));
			continue;
		}

		/*
		 * ISO 11783-5 §9.4.2 / IEC 61162-3:
		 * The 250 ms conflict-detection window opens at TRANSMISSION
		 * TIME, not after the ACK is received.  We must not block on
		 * the TX callback before starting this window.
		 */
		int64_t deadline = k_uptime_get() + 250;
		bool conflict = false;

		while (k_uptime_get() < deadline) {
			int64_t rem = deadline - k_uptime_get();
			struct can_frame rx;

			if (k_msgq_get(&n2k_mgmt_q, &rx, K_MSEC(rem)) != 0) {
				break;   /* window expired — no conflict */
			}
			/* Only address-claim frames are relevant during startup. */
			if (((rx.id >> 16) & 0xFFU) != 0xEEU) {
				continue;
			}
			if (conflict_check(&rx)) {
				conflict = true;
				break;   /* yielded; g_sa already incremented */
			}
		}

		if (conflict) {
			/* A real device just answered — the bus is populated.
			 * Give the fresh SA a full set of unconfirmed attempts
			 * of its own rather than inheriting the old SA's count. */
			unconfirmed_attempts = 0;
			continue;   /* retry with the new g_sa */
		}

		/*
		 * No conflict in 250 ms: address is ours per ISO 11783-5 §9.4.
		 *
		 * Now wait for the TX callback to confirm the claim frame actually
		 * reached the wire.  The callback may be delayed if the bus was
		 * busy with higher-priority traffic during the conflict window.
		 *
		 * IEC 61162-3 / ISO 11783-5 recovery cases:
		 *   TX OK          → address confirmed, done.
		 *   TX error+busoff → recover controller, retry same SA.
		 *   TX error only   → retry same SA (transient ACK failure).
		 *   TX never done   → bus healthy but still busy; re-queue and
		 *                     wait once more before giving up.
		 *
		 * On a bus with no other device present, none of the above ever
		 * succeeds — a CAN frame can't be ACKed without another
		 * transceiver on the wire to assert the ACK bit. That's a normal
		 * condition (bench test, boat wiring not yet connected), not a
		 * fault, so after N2K_CLAIM_MAX_UNCONFIRMED_ATTEMPTS we stop
		 * blocking startup on it and let the caller proceed with the SA
		 * unconfirmed. mgmt_fn() then keeps retrying in the background.
		 */
		{
			int tx_result = k_sem_take(&claim_tx_sem, K_MSEC(1000));
			enum can_state cs;
			can_get_state(s_can, &cs, NULL);

			if (tx_result == 0 && claim_tx_err == 0) {
				/* TX confirmed on wire — address claimed. */
				LOG_INF("N2K: address claimed SA=0x%02X", g_sa);
				s_claim_confirmed = true;
				break;
			}

			if (cs == CAN_STATE_BUS_OFF) {
				LOG_WRN("N2K: bus-off after claim window "
					"(tx=%d err=%d); SA=0x%02X",
					tx_result, claim_tx_err, g_sa);
				busoff_recover(2000);
				k_sleep(K_MSEC(50));
			} else if (tx_result == 0 && claim_tx_err != 0) {
				/* Callback fired but reported an error; bus is OK. */
				LOG_WRN("N2K: claim TX error %d (state=%d); SA=0x%02X",
					claim_tx_err, cs, g_sa);
			} else {
				/*
				 * tx_result != 0: callback never fired in 1250 ms.
				 * The frame is auto-retransmitting; adding another
				 * frame would jam all three TX mailbox slots.
				 * Recover instead of piling on.
				 */
				LOG_WRN("N2K: claim TX timeout 1.25s "
					"(state=%d); SA=0x%02X", cs, g_sa);
				busoff_recover(2000);
			}

			if (++unconfirmed_attempts >= N2K_CLAIM_MAX_UNCONFIRMED_ATTEMPTS) {
				LOG_WRN("N2K: no ACK after %u attempts — bus appears "
					"empty (no other N2K devices). Proceeding with "
					"SA=0x%02X unconfirmed; will keep retrying in the "
					"background every %d s until a real device answers.",
					unconfirmed_attempts, g_sa,
					N2K_CLAIM_RECHECK_INTERVAL_MS / 1000);
				s_claim_confirmed = false;
				break;
			}

			continue;
		}
	}

	k_thread_create(&n2k_mgmt_td, n2k_mgmt_stack, MGMT_STACK_SIZE,
			mgmt_fn, NULL, NULL, NULL,
			MGMT_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&n2k_mgmt_td, "n2k_mgmt");

	k_thread_create(&discover_td, discover_stack, DISCOVER_STACK_SIZE,
			discover_fn, NULL, NULL, NULL,
			MGMT_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&discover_td, "n2k_discover");

	return 0;
}

uint8_t n2k_sa_get(void)
{
	return g_sa;
}

bool n2k_sa_confirmed(void)
{
	return s_claim_confirmed;
}

void n2k_send_iso_request(uint32_t requested_pgn)
{
	struct can_frame f = {0};

	f.id      = pdu1_id(0xEAU, N2K_ADDR_GLOBAL, g_sa);
	f.flags   = CAN_FRAME_IDE;
	f.dlc     = 8;
	f.data[0] = (uint8_t)(requested_pgn & 0xFFU);
	f.data[1] = (uint8_t)((requested_pgn >> 8) & 0xFFU);
	f.data[2] = (uint8_t)((requested_pgn >> 16) & 0xFFU);
	for (int i = 3; i < 8; i++) {
		f.data[i] = 0xFFU;   /* pad, standard ISO 11783/N2K convention */
	}
	n2k_can_send(s_can, &f, K_MSEC(100));
}

void n2k_discover_devices(void)
{
	LOG_INF("N2K: broadcasting ISO Request for PGN 60928 (device discovery)");
	n2k_send_iso_request(N2K_PGN_ISO_ADDR_CLAIM);
}

void n2k_request_product_info(void)
{
	LOG_INF("N2K: broadcasting ISO Request for PGN 126996 (product info)");
	n2k_send_iso_request(N2K_PGN_PRODUCT_INFO);
}

static void discover_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a); ARG_UNUSED(b); ARG_UNUSED(c);

	while (1) {
		k_sleep(DISCOVER_INTERVAL);
		n2k_discover_devices();
		/* Space the two broadcast requests apart so replies don't
		 * all contend for the bus at once. */
		k_sleep(K_SECONDS(2));
		n2k_request_product_info();
	}
}

static void tx_noop_cb(const struct device *dev, int error, void *user_data)
{
	ARG_UNUSED(dev); ARG_UNUSED(error); ARG_UNUSED(user_data);
}

int n2k_can_send(const struct device *dev, const struct can_frame *frame,
		 k_timeout_t timeout)
{
	return can_send(dev, frame, timeout, tx_noop_cb, NULL);
}

int n2k_send_frame(const struct can_frame *frame)
{
	if (s_can == NULL) {
		return -ENODEV;
	}
	return n2k_can_send(s_can, frame, K_MSEC(100));
}

int n2k_build_temp_frames(uint8_t pgn_id, uint8_t instance, uint8_t source,
                           float temp_k, struct can_frame out[N2K_TEMP_MAX_FRAMES])
{
	uint8_t sa = n2k_sa_get();
	struct can_frame *f = &out[0];

	memset(f, 0, sizeof(*f));
	f->flags = CAN_FRAME_IDE;
	f->dlc   = 8;

	switch (pgn_id) {

	case N2K_PGNCFG_TEMP: {
		/* PGN 130312 – Temperature, 0.01 K/bit */
		if (temp_k > 655.35f) { temp_k = 655.35f; }
		uint16_t raw = (uint16_t)(temp_k * 100.0f);
		f->id      = n2k_can_id(N2K_PGN_TEMP, N2K_PRIORITY, sa);
		f->data[0] = 0;
		f->data[1] = instance;
		f->data[2] = source;
		f->data[3] = raw        & 0xFFU;
		f->data[4] = (raw >> 8) & 0xFFU;
		f->data[5] = 0xFFU;
		f->data[6] = 0xFFU;
		f->data[7] = 0xFFU;
		return 1;
	}

	case N2K_PGNCFG_TEMP_EXT: {
		/* PGN 130316 – Temperature Extended Range, 0.001 K/bit */
		uint32_t raw = (uint32_t)(temp_k * 1000.0f);
		f->id      = n2k_can_id(N2K_PGN_TEMP_EXT, N2K_PRIORITY, sa);
		f->data[0] = 0;
		f->data[1] = instance;
		f->data[2] = source;
		f->data[3] = raw         & 0xFFU;
		f->data[4] = (raw >>  8) & 0xFFU;
		f->data[5] = (raw >> 16) & 0xFFU;
		f->data[6] = 0xFFU;
		f->data[7] = 0xFFU;
		return 1;
	}

	case N2K_PGNCFG_ENV_PARAMS: {
		/*
		 * PGN 130311 – Environmental Parameters (8 bytes, no instance field):
		 *   Byte 0:   SID
		 *   Byte 1:   bits[5:0]=Temperature Source, bits[7:6]=Humidity Source(N/A=3)
		 *   Bytes 2-3: Temperature uint16 LE, 0.01 K/bit (unsigned, N/A=0xFFFF)
		 *   Bytes 4-5: Humidity int16 LE — SIGNED (canboat.json:
		 *              Signed=true, UnknownValue=0x7FFF), N/A=0x7FFF not
		 *              0xFFFF. Same signed-N/A mistake as % Engine
		 *              Load/Torque/Alternator Potential/Fuel Rate in
		 *              N2K_PGNCFG_ENGINE_DYN above — 0xFFFF here would
		 *              decode as a real (bogus) -0.01% humidity reading,
		 *              not "not available".
		 *   Bytes 6-7: Atmospheric Pressure uint16 LE (unsigned, N/A=0xFFFF)
		 */
		if (temp_k > 655.35f) { temp_k = 655.35f; }
		uint16_t raw = (uint16_t)(temp_k * 100.0f);
		f->id      = n2k_can_id(N2K_PGN_ENV_PARAMS, N2K_PRIORITY, sa);
		f->data[0] = 0;
		f->data[1] = (uint8_t)((3U << 6) | (source & 0x3FU));  /* humidity src N/A */
		f->data[2] = raw        & 0xFFU;
		f->data[3] = (raw >> 8) & 0xFFU;
		f->data[4] = 0xFFU;   /* humidity N/A, signed lo byte */
		f->data[5] = 0x7FU;   /* humidity N/A, signed hi byte */
		f->data[6] = 0xFFU;   /* pressure N/A */
		f->data[7] = 0xFFU;
		return 1;
	}

	case N2K_PGNCFG_ENGINE_DYN: {
		/*
		 * PGN 127489 – Engine Parameters Dynamic (26 bytes, fast-packet, 4 frames).
		 * All fields N/A except engine instance and one temperature field.
		 * source=0 → Oil Temperature (payload bytes 3-4, 0.1 K/bit)
		 * source=1 → Engine/Coolant Temperature (payload bytes 5-6, 0.1 K/bit)
		 * instance → Engine Instance (payload byte 0)
		 */
		uint8_t payload[26];
		memset(payload, 0xFF, sizeof(payload));
		payload[0]  = instance;                  /* Engine Instance */
		payload[24] = 0x7F;                      /* % Engine Load N/A */
		payload[25] = 0x7F;                      /* % Engine Torque N/A */

		/*
		 * Alternator Potential (bytes 7-8) and Fuel Rate (bytes 9-10) are
		 * SIGNED 16-bit NUMBER fields — confirmed against canboat.json:
		 * both have Signed=true, UnknownValue=0x7FFF (32767), NOT 0xFFFF.
		 * The blanket 0xFF fill leaves them at 0xFFFF, which as a signed
		 * 16-bit value is -1 (i.e. -0.01 V / -0.1 L/h after resolution
		 * scaling) — a real, if nonsensical, negative reading, not "not
		 * available". canboatjs parses it as exactly that, so Signal K
		 * shows a bogus alternator voltage and fuel rate instead of
		 * nothing. Only the high byte needs correcting to 0x7F; the low
		 * byte (0xFF) is shared between both sentinel patterns. Same
		 * signed-N/A class of bug as % Engine Load/Torque above — those
		 * two were already handled correctly, these two were missed.
		 */
		payload[8]  = 0x7F;                      /* Alternator Potential N/A (signed hi byte) */
		payload[10] = 0x7F;                      /* Fuel Rate N/A (signed hi byte) */

		/*
		 * Discrete Status 1/2 (bytes 20-21, 22-23) are BITLOOKUP fields —
		 * each of the 16 bits is an independently-named fault flag (Check
		 * Engine, Over Temperature, Low Oil Pressure, ...; confirmed
		 * against canboat's own PGN definition, docs/canboat.json,
		 * LookupBitEnumeration ENGINE_STATUS_1/2 — every bit is assigned,
		 * there is no reserved "N/A" pattern the way plain NUMBER fields
		 * use 0xFFFF/0x7FFF). Leaving these in the blanket 0xFF fill above
		 * sets every bit — i.e. reports all 16 fault conditions on both
		 * status words as simultaneously active. Confirmed on-device: a
		 * real Signal K instance showed a full page of engine alarm
		 * notifications (Check Engine, Over Temperature, Low Oil
		 * Pressure, ...) that were entirely artifacts of this, not real
		 * conditions. 0x00 (no bits set) is the correct "no fault
		 * reported" value for a device — like this one — that has no
		 * actual engine fault sensors to report from.
		 */
		payload[20] = 0x00;                      /* Discrete Status 1 lo */
		payload[21] = 0x00;                      /* Discrete Status 1 hi */
		payload[22] = 0x00;                      /* Discrete Status 2 lo */
		payload[23] = 0x00;                      /* Discrete Status 2 hi */

		if (source == 0U) {
			/* Oil Temperature: bytes 3-4, resolution 0.1 K/bit */
			uint16_t raw = (uint16_t)(temp_k * 10.0f);
			payload[3] = raw        & 0xFFU;
			payload[4] = (raw >> 8) & 0xFFU;
		} else {
			/* Engine/Coolant Temperature: bytes 5-6, resolution 0.01 K/bit */
			uint16_t raw = (uint16_t)(temp_k * 100.0f);
			payload[5] = raw        & 0xFFU;
			payload[6] = (raw >> 8) & 0xFFU;
		}

		uint32_t can_id = n2k_can_id(N2K_PGN_ENGINE_DYN, N2K_PRIORITY, sa);
		uint8_t  seq    = s_fp_seq & 0x07U;
		s_fp_seq = (uint8_t)((s_fp_seq + 1U) & 0x07U);

		/* Fast-packet frame 0: byte[0]=(seq<<5)|0, byte[1]=total_bytes, bytes[2-7]=payload[0..5] */
		out[0].id      = can_id;
		out[0].flags   = CAN_FRAME_IDE;
		out[0].dlc     = 8;
		out[0].data[0] = (uint8_t)((seq << 5) | 0x00U);
		out[0].data[1] = (uint8_t)sizeof(payload);
		memcpy(&out[0].data[2], payload, 6);

		/* Continuation frames: byte[0]=(seq<<5)|N, bytes[1-7]=next 7 payload bytes */
		size_t  offset = 6;
		uint8_t fn     = 1;
		while (offset < sizeof(payload)) {
			size_t chunk = (sizeof(payload) - offset < 7U)
			             ? (sizeof(payload) - offset) : 7U;
			out[fn].id      = can_id;
			out[fn].flags   = CAN_FRAME_IDE;
			out[fn].dlc     = 8;
			out[fn].data[0] = (uint8_t)((seq << 5) | fn);
			memcpy(&out[fn].data[1], &payload[offset], chunk);
			if (chunk < 7U) {
				memset(&out[fn].data[1 + chunk], 0xFFU, 7U - chunk);
			}
			offset += chunk;
			fn++;
		}
		return (int)fn;
	}

	case N2K_PGNCFG_TRANS_DYN: {
		/*
		 * PGN 127493 – Transmission Parameters, Dynamic (single frame).
		 * instance = engine/transmission instance (payload byte 0)
		 * source   = unused (oil temperature is the only temp field)
		 * Byte 0:   Engine Instance
		 * Byte 1:   Transmission Gear (2-bit N/A=3) | Reserved (6-bit) = 0xFF
		 * Bytes 2-3: Oil Pressure uint16 LE, 100 Pa/bit — N/A = 0xFFFF
		 * Bytes 4-5: Oil Temperature uint16 LE, 0.1 K/bit
		 * Byte 6:   Discrete Status 1 — BITLOOKUP, no N/A pattern; 0x00
		 *           (no bits set = no fault reported), NOT 0xFF — see
		 *           the identical fix/comment in N2K_PGNCFG_ENGINE_DYN
		 *           above for why (confirmed against canboat's own PGN
		 *           definition; this byte was previously mislabeled
		 *           "N/A = 0xFF" here, which actually means all 5 named
		 *           transmission faults — Check Transmission, Over
		 *           Temperature, Low Oil Pressure, Low Oil Level, Sail
		 *           Drive — reporting simultaneously active).
		 * Byte 7:   pad 0xFF (this one genuinely is RESERVED per the
		 *           PGN definition, not a lookup/bitfield — 0xFF is
		 *           correct here)
		 */
		uint16_t raw = (uint16_t)(temp_k * 10.0f);
		f->id      = n2k_can_id(N2K_PGN_TRANS_DYN, N2K_PRIORITY, sa);
		f->data[0] = instance;
		f->data[1] = 0xFFU;          /* gear=N/A | reserved=all 1s */
		f->data[2] = 0xFFU;          /* oil pressure N/A */
		f->data[3] = 0xFFU;
		f->data[4] = raw        & 0xFFU;
		f->data[5] = (raw >> 8) & 0xFFU;
		f->data[6] = 0x00U;          /* discrete status 1 — no faults */
		f->data[7] = 0xFFU;
		return 1;
	}

	default:
		return 0;
	}
}

int n2k_build_switch_frame(uint8_t instance, const uint8_t states[4],
                            struct can_frame *out)
{
	memset(out, 0, sizeof(*out));
	out->flags = CAN_FRAME_IDE;
	out->dlc   = 8;
	out->id    = n2k_can_id(N2K_PGN_BINARY_SWITCH_STATUS, N2K_PRIORITY, n2k_sa_get());
	out->data[0] = instance;

	/* Byte 1 = indicators 1-4 (this device's 4 channels), 2 bits each:
	 * 0=Off 1=On 2=Error 3=Unavailable (BINARY_STATUS lookup). */
	uint8_t b1 = 0;
	for (int i = 0; i < 4; i++) {
		uint8_t v = states[i] ? 1U : 0U;
		b1 |= (uint8_t)((v & 0x3U) << (i * 2));
	}
	out->data[1] = b1;

	/* Bytes 2-7 = indicators 5-28 — this device doesn't own those
	 * channels, report Unavailable (0b11 repeating = 0xFF). */
	for (int i = 2; i < 8; i++) {
		out->data[i] = 0xFFU;
	}

	return 0;
}
