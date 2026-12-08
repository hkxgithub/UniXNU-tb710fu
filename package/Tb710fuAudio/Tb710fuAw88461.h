/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The Awinic AW88461 smart amplifier, as TB710FU wires it: four parts on i2c_hub_4 at 0x34..0x37
 * (sm8650-lenovo-tb710fu.dts: awinic_1@34 .. awinic_4@37, compatible "awinic,aw88461",
 * awinic,audio-channel 0..3, sound-name-prefix AMP0..AMP3, firmware-name
 * "awinic/aw88461_tb710fu.bin"). Each part takes one slot of the "Secondary TDM0 Playback" link
 * (dai-tdm-slot-num 4, dai-tdm-slot-width 32, dai-tdm-slot-rx-mask <1 1 1 1>).
 *
 * This module is the part's logic only: it never touches a bus register file itself, it calls the
 * caller's 16-bit register read/write (Tb710fuGeniI2c over the hub channel in the driver). That
 * keeps the probe/init/volume/mute sequencing testable on a host with a fake register file.
 *
 * Register semantics used here, and where they come from:
 *  - the init sequence is the stock ACF profile, starting with interrupt mask 0x03 = 0xffff.
 *  - the 0x2308 register definitions put startup mute (ULS_HMUTE) and runtime mute (HMUTE)
 *    in SYSCTRL at 0x04. Release startup mute once the playback clock and boost are stable.
 *  - optional hardware volume uses SYSCTRL2 at 0x05, bits 9:0, with 0.0940625 dB per step.
 *  - the probe reads 0x0000..0x0003 and calls a part present when three of the four reads answer
 *    and at least one value is neither 0xFFFF (a floating bus) nor zero. The ACF's per-profile
 *    identity word is recorded with it as the board's identity evidence. */
#ifndef TB710FU_AW88461_H
#define TB710FU_AW88461_H

#include <stdint.h>

#include "Tb710fuAcf.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TB710FU_AMP_COUNT 4u
#define TB710FU_AMP_ADDRESS_FIRST 0x34u     /* awinic_1@34; the DTS gives 0x34..0x37 */
#define TB710FU_AMP_CHANNELS 4u
#define TB710FU_AMP_PROBE_REGISTERS 4u
#define TB710FU_AMP_REG_STATUS 0x0001u
#define TB710FU_AMP_REG_CONTROL 0x0004u
#define TB710FU_AMP_CONTROL_HMUTE (1u << 8)
#define TB710FU_AMP_CONTROL_ULS_HMUTE (1u << 15)
#define TB710FU_AMP_REG_VOLUME 0x0005u
#define TB710FU_AMP_VOLUME_MASK 0x03FFu
#define TB710FU_AMP_VOLUME_MIN_DB (-96)
#define TB710FU_AMP_MAX_WRITE_ERRORS 8u

typedef struct {
    /* 16-bit register address, 16-bit value: returns 0 on success. */
    int (*write)(void *context, uint16_t address, uint16_t value);
    int (*read)(void *context, uint16_t address, uint16_t *value);
    void *context;
} Tb710fuAmpBus;

typedef struct {
    uint8_t address;
    uint8_t channel;
    uint8_t present;
    uint8_t muted;
    uint8_t output_enabled;
    uint16_t status_word;
    uint16_t profile_attenuation;
    uint16_t probe[TB710FU_AMP_PROBE_REGISTERS];
    uint32_t identity;         /* the ACF profile's identity word */
    uint32_t reads, read_errors;
    uint32_t writes, write_errors;
    uint32_t pairs, pair_errors;
    uint32_t readback, readback_bad;
    int32_t volume_db;
    Tb710fuAmpBus bus;         /* copied by the probe; load/mute/volume use it */
} Tb710fuAmp;

/* Reads the identity registers of one part. Returns 0 when the part answered (amp->present set),
 * -1 when it did not; the raw reads stay in amp->probe either way. */
int tb710fu_amp_probe(Tb710fuAmp *amp, const Tb710fuAmpBus *bus, uint8_t address, uint8_t channel,
                      uint32_t identity);

/* Replays the profile's register pairs in order. verify_every > 0 reads back every N-th written
 * pair and counts differences. Returns 0 when every write was accepted, -1 otherwise. */
int tb710fu_amp_load(Tb710fuAmp *amp, const Tb710fuAcf *acf, const Tb710fuAcfRecord *record,
                     uint32_t verify_every);

/* Clears the startup mute once SYSST reports a stable playback path. */
int tb710fu_amp_enable(Tb710fuAmp *amp);

/* Updates HMUTE without changing SYSCTRL's other fields. */
int tb710fu_amp_mute(Tb710fuAmp *amp, int mute);

/* The 10-bit attenuation word for a level in dB (-96..0). */
uint16_t tb710fu_amp_volume_word(int32_t db);

/* Adds user attenuation to the loaded profile's attenuation. Returns 0 on success. */
int tb710fu_amp_volume(Tb710fuAmp *amp, int32_t db);

#ifdef __cplusplus
}
#endif
#endif
