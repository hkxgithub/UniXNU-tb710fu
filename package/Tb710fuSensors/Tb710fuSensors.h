// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Starts TB710FU ADSP Sensor PD (FastRPC + QRTR/QMI 400 + STK6B9X ALS -> auto-brightness).
// Must be called in bsd_init() AFTER tb710fu_adsp_probe() and BEFORE native_gpu_addon_release().
// Gated by boot-arg tb710fu-als=1 (default off).
void   tb710fu_sensors_start(void);

// Returns latest ambient light in milli-lux (e.g. 125400 = 125.4 lux), or -1 if no valid sample yet.
int32_t tb710fu_als_get_mlux(void);

// Diagnostic status report for sysctl kern.tb710fu_als_status.
size_t tb710fu_sensors_report(char *dst, size_t cap);

#ifdef __cplusplus
}
#endif
