#ifndef RX482_TDA18271_ISDBT_H
#define RX482_TDA18271_ISDBT_H

#include "saa7164_pci.h"
#include <stdint.h>

/*
 * NXP TDA18271 / TDA18271C1 ISDB-T (6 MHz) tuner prototype helper.
 *
 * In PhilMAS_D05210FC.sys, CTUNERID_8A_MOONFISH probes the TDA18271 chip ID
 * (reg 0x00, bits [6:0]: 0x03 = C1, 0x04 = C2) and dispatches to
 * CTDA18271 or CTDA18271C1::tmSetIsdbtFrequency.
 */

#define TDA18271_DEFAULT_I2C_ADDR  0xC0 /* 8-bit I2C address (7-bit 0x60) */
#define TDA18271_ISDBT_IF_HZ       4000000u /* 4.0 MHz low-IF typical for 6 MHz ISDB-T */

enum tda18271_rev {
    TDA18271_REV_UNKNOWN = 0,
    TDA18271_REV_C1      = 1,
    TDA18271_REV_C2      = 2,
};

struct tda18271_tuner {
    struct saa7164_ops ops;
    uint8_t            i2c_addr;
    enum tda18271_rev  rev;
    uint32_t           if_freq_hz;
    uint8_t            regs[39];
};

/* Convert Japanese UHF physical channel (13..62) to center frequency in Hz */
int isdbt_uhf_ch_to_freq_hz(int ch, uint32_t *freq_hz_out);

/* Read TDA18271 registers (0x00..0x26) and identify C1 vs C2 revision */
int tda18271_probe(struct tda18271_tuner *t, uint8_t *id_reg_out);

/* Initialize TDA18271C1 register map & power on (from PhilMAS_D05210FC.sys tmInitTuner) */
int tda18271_init(struct tda18271_tuner *t);

/* Tune TDA18271C1 to Japanese UHF ISDB-T 6 MHz (IF=4.0 MHz, std=0x19) */
int tda18271_set_isdbt_freq(struct tda18271_tuner *t, uint32_t freq_hz);

#endif /* RX482_TDA18271_ISDBT_H */
