/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Entry points exported by Tb710fuInputProbe.cpp for the boot-time service
 * list in package/Macos27Services.cpp. Everything else in this directory is
 * plain C and is meant to be called only from those three functions.
 */
#ifndef TB710FU_INPUT_H
#define TB710FU_INPUT_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Reads tb710fu-touch / tb710fu-keys (and the tuning args) from the boot
 * arguments and starts the subsystems that are switched on. Returns 0 in every
 * case: this subsystem reports by log line, never by failing the boot. */
int tb710fu_input_start(void);

/* Terminal stop: both worker threads end with thread_terminate(), so a stopped
 * subsystem cannot be restarted in the same boot. */
void tb710fu_input_stop(void);

/* Optional: validate the stock novatek_nt36532_fw.bin packed by the merge as an
 * addon blob. Never uploads anything to the controller. Returns 0 when the
 * image parses and the DLM checksum matches. */
int tb710fu_input_firmware_check(const void *image, unsigned bytes);

/* Shared IOLock-protected SM8650 GCC QUP1 clock vote register (0x152008). */
uint32_t tb710fu_qup1_vote_update(uint32_t mask, uint32_t value);

/* Dual SY7758 backlight power & brightness control (i2c6 master + i2c2 slave). */
void tb710fu_backlight_init(void);
bool tb710fu_backlight_power(bool on);
bool tb710fu_backlight_is_off(void);
int tb710fu_backlight_set_level(uint32_t level);
void tb710fu_backlight_report(void);
int tb710fu_backlight_panel_get(int *percent);
int tb710fu_backlight_panel_set(int percent);
bool tb710fu_backlight_start_native(int *percent);
void tb710fu_backlight_submit_native(uint64_t bits);

/* Ambient-light auto-brightness control (fed by Tb710fuSensors STK6B9X ALS). */
void tb710fu_backlight_auto_enable(int enabled);
int  tb710fu_backlight_auto_get_enabled(void);
void tb710fu_backlight_auto_lux(uint32_t milli_lux);
bool tb710fu_backlight_auto_tick(void);
void tb710fu_backlight_auto_get_info(uint32_t *out_mlux, int32_t *out_trim,
                                     uint32_t *out_goal, uint32_t *out_cur);

/* COM5 diagnostic report for touch and hardware keys. */
void tb710fu_input_report(void);

#ifdef __cplusplus
}
#endif

#endif /* TB710FU_INPUT_H */
