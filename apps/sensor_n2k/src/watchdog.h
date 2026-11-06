#ifndef WATCHDOG_H_
#define WATCHDOG_H_

#include <stdint.h>

/* Software check-in slots. A thread registers once, then must call
 * watchdog_checkin() more often than WD_CHECKIN_MAX_MS. */
#define WD_SLOT_DIAG   0
#define WD_SLOT_PULSE  1
#define WD_SLOT_COUNT  4

/* Reset-cause bits reported in the diagnostic frame. */
#define WD_CAUSE_WATCHDOG  BIT(0)
#define WD_CAUSE_POWER_ON  BIT(1)
#define WD_CAUSE_PIN       BIT(2)
#define WD_CAUSE_SOFTWARE  BIT(3)
#define WD_CAUSE_BROWNOUT  BIT(4)
#define WD_CAUSE_LOCKUP    BIT(5)
#define WD_CAUSE_OTHER     BIT(6)

/* Call first thing in main(). Latches why we booted, bumps the retained
 * boot/watchdog-reset counters, then starts the IWDG and its feeder. */
void watchdog_init(void);

void watchdog_register(uint8_t slot);
void watchdog_checkin(uint8_t slot);

/* Progress marker for a slot: where the thread is right now. On a stall the
 * feeder snapshots it into retained RAM so the next boot can report where the
 * thread was stuck (DIAG3). Single volatile byte store; cheap. */
void watchdog_stage(uint8_t slot, uint8_t stage);

/* Post-mortem of the previous boot's watchdog stall (valid when
 * watchdog_prev_stall_mask() != 0). */
uint8_t  watchdog_prev_stall_mask(void);          /* bit per stalled slot   */
uint8_t  watchdog_prev_stage(uint8_t slot);       /* slot's last stage      */
uint8_t  watchdog_prev_stall_age_s(void);         /* worst check-in age, s  */
uint16_t watchdog_prev_stall_uptime_s(void);
uint8_t  watchdog_prev_stall_tstate(void);      /* uptime at detection    */

uint8_t watchdog_reset_cause(void);   /* WD_CAUSE_* bits for this boot      */
uint8_t watchdog_boot_id(void);       /* +1 every boot, wraps at 256         */
uint8_t watchdog_wdt_resets(void);    /* watchdog resets since power-up, sat. */

/* Pulse-input edge-storm trips since power-up. ISR-safe. */
void    watchdog_note_storm(void);
uint8_t watchdog_storm_trips(void);

#endif /* WATCHDOG_H_ */
