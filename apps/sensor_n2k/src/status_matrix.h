#ifndef STATUS_MATRIX_H_
#define STATUS_MATRIX_H_

#include <stdbool.h>
#include <stdint.h>

/* Start the LED-matrix status display (timer + composer thread). */
int status_matrix_init(void);

/* Startup animation until the firmware has finished initialising. */
void status_matrix_set_boot(bool boot);

/* Host-supplied network state (CFG_PARAM_HOST_STATUS, see sensor_config.h). */
void status_matrix_set_host(uint8_t flags);

/* Stop/restart the scan interrupt around timing-critical code (1-Wire).
 * The display blanks for the duration; call from one thread only. */
void status_matrix_pause(bool pause);

#endif /* STATUS_MATRIX_H_ */
