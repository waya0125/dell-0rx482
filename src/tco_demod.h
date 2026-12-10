#ifndef RX482_TCO_DEMOD_H
#define RX482_TCO_DEMOD_H

#include "saa7164_pci.h"
#include <stdbool.h>
#include <stdint.h>

/*
 * CTCOChannelDecoder (Toshiba TC9050x / TC90522-family ISDB-T demodulator)
 * Extracted from PhilMAS_D05210FC.sys (R214187.exe, v7.6.10.0)
 *
 * Used inside CTUNERID_8A_MOONFISH alongside NXP TDA18271 / TDA18271C1.
 */

#define TCO_DEFAULT_I2C_ADDR    0x20 /* 8-bit I2C address (override from board descriptor) */
#define TCO_RESET_GPIO_PIN      0

struct tco_demod {
    struct saa7164_ops ops;
    uint8_t i2c_addr;
};

struct tco_reg_pair {
    uint8_t reg;
    uint8_t val;
};

/* Initialize demodulator: GPIO pin 0 reset (0 -> 10ms -> 1 -> 1ms) + 25 register writes */
int tco_demod_init(struct tco_demod *d);

/* Enable or disable AGC (writes regs 0x04, 0x03, 0x1c) */
int tco_demod_enable_agc(struct tco_demod *d, bool enable);

/* Trigger acquisition: write 0x01<-0x40, 9-byte sync block (reg 0xb2..0xb9), poll up to 20x100ms */
int tco_demod_acquire(struct tco_demod *d, bool *locked_out);

/* Check lock state: (reg 0x80 & 0x28) == 0 && (reg 0xb0 & 0x0f) >= 8 */
int tco_demod_get_lock_state(struct tco_demod *d, bool *locked_out);

/* Read signal strength 0..100 using 24-bit CN register (0x8b..0x8d) and 100-step driver table */
int tco_demod_get_signal_strength(struct tco_demod *d, uint32_t *strength_out, uint32_t *raw_cn_out);

/* Read signal quality (0, 50, or 100) from TMCC 64QAM layer BER (regs 0xb3..0xb6, 0x9d/0xa0/0xa3) */
int tco_demod_get_signal_quality(struct tco_demod *d, uint32_t *quality_out);

/* Helper exposed for unit testing: convert 24-bit raw CN value to 0..100 strength */
uint32_t tco_cn_raw_to_strength(uint32_t raw_cn);

#endif /* RX482_TCO_DEMOD_H */
