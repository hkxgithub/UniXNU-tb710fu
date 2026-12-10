/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* TB710FU SM8650Q-AB Adreno 750 (0x43051401) native kernel driver entry points.
 *
 * Lifecycle:
 *   1. tb710fu_a750_prepare_firmware() runs synchronously in
 *      native_tb710fu_services_start() BEFORE kern_exec.c releases the
 *      NGPUADD2 RAM addon. It inflates and SHA-256 verifies
 *      Gpu/Firmware/{gmu_gen70900.bin,gen70900_sqe.fw,gen70900_zap.mbn}
 *      into kernel RAM when gpu-metal=1 or gpu-power >= 1 is set.
 *   2. tb710fu_a750_start() runs in cdc_display_thread right after COM5 is
 *      live and the post-root settle window finishes, immediately before
 *      native_tb710fu_gop_display_start(), so AGXAccelerator is published in
 *      IORegistry before WindowServer calls MTLCreateSystemDefaultDevice().
 *   3. tb710fu_a750_report() dumps staged bring-up status and live
 *      NativeAdreno / Metal telemetry to COM5 on the "gpu" shell verb.
 */
#ifndef TB710FU_A750_H
#define TB710FU_A750_H

#ifdef __cplusplus
extern "C" {
#endif

void tb710fu_a750_prepare_firmware(void);
void tb710fu_a750_start(void);
void tb710fu_a750_report(void);
int tb710fu_a750_temp_deci_c(void);

#ifdef __cplusplus
}
#endif

#endif /* TB710FU_A750_H */
