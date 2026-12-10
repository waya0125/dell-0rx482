#include "tco_demod.h"

#include <stddef.h>

/* 25-entry init table from PhilMAS_D05210FC.sys (.data VA 0x136228 / 0x136244) */
static const struct tco_reg_pair k_tco_init_table[25] = {
    { 0x13, 0x3e }, { 0x14, 0xf0 }, { 0x16, 0x09 }, { 0x1c, 0x2a }, { 0x1d, 0xaa },
    { 0x1e, 0xa2 }, { 0x1f, 0x08 }, { 0x20, 0x00 }, { 0x22, 0x80 }, { 0x30, 0x28 },
    { 0x31, 0x0c }, { 0x32, 0xd8 }, { 0x34, 0x0f }, { 0x38, 0x00 }, { 0x39, 0xca },
    { 0x3b, 0x31 }, { 0x3c, 0x3f }, { 0x50, 0x04 }, { 0x51, 0x58 }, { 0x58, 0x60 },
    { 0x75, 0x22 }, { 0x76, 0x02 }, { 0x77, 0x01 }, { 0xc2, 0x10 }, { 0xef, 0x00 },
};

/* 9-byte acquisition sync block from PhilMAS_D05210FC.sys (.data VA 0x1363f0) */
static const uint8_t k_tco_acquire_seq[9] = {
    0xb2, 0x3d, 0x25, 0x8b, 0x4b, 0x3f, 0xff, 0xff, 0xfc
};

/*
 * 100-entry CN raw threshold table from PhilMAS_D05210FC.sys (.data VA 0x136260..0x1363ec).
 * Index 0 corresponds to strength=100 (best CN, smallest raw value);
 * Index 99 corresponds to strength=1  (worst CN, largest raw value).
 */
static const uint32_t k_tco_cn_table[100] = {
    0x000016, 0x000017, 0x000018, 0x000019, 0x00001a, 0x00001b, 0x00001c, 0x00001d, 0x00001f, 0x000020,
    0x000021, 0x000023, 0x000024, 0x000026, 0x000028, 0x00002a, 0x00002c, 0x00002e, 0x000030, 0x000032,
    0x000035, 0x000038, 0x00003b, 0x00003e, 0x000041, 0x000045, 0x000048, 0x00004d, 0x000051, 0x000056,
    0x00005b, 0x000061, 0x000067, 0x00006d, 0x000074, 0x00007c, 0x000084, 0x00008e, 0x000098, 0x0000a3,
    0x0000af, 0x0000bc, 0x0000cb, 0x0000db, 0x0000ed, 0x000101, 0x000118, 0x000131, 0x00014d, 0x00016c,
    0x000190, 0x0001b8, 0x0001e6, 0x00021b, 0x000257, 0x00029c, 0x0002ec, 0x000348, 0x0003b5, 0x000434,
    0x0004ca, 0x00057c, 0x000650, 0x00074f, 0x000883, 0x0009f9, 0x000bc2, 0x000df4, 0x0010ac, 0x00140d,
    0x001847, 0x001d96, 0x002448, 0x002cc0, 0x00377d, 0x004521, 0x005676, 0x006c7e, 0x00887a, 0x00abfb,
    0x00d8fa, 0x0111ee, 0x0159ed, 0x01b4da, 0x0227a4, 0x02b88e, 0x036fa8, 0x045765, 0x057d7b, 0x06f42b,
    0x08d42a, 0x0b3fa1, 0x0e66fb, 0x12911f, 0x182a40, 0x1fe0f0, 0x2ae5c1, 0x3b8f40, 0x5783f8, 0x953500,
};

static int tco_write_reg(struct tco_demod *d, uint8_t reg, uint8_t val) {
    uint8_t buf[2] = { reg, val };
    return d->ops.i2c_write(d->ops.ctx, d->i2c_addr, buf, sizeof(buf));
}

static int tco_read_regs(struct tco_demod *d, uint8_t reg, uint8_t *out, size_t len) {
    return d->ops.i2c_read(d->ops.ctx, d->i2c_addr, &reg, 1, out, len);
}

int tco_demod_init(struct tco_demod *d) {
    if (!d || !d->ops.i2c_write || !d->ops.gpio_set || !d->ops.sleep_ms) return -1;

    /* Reset pulse on GPIO pin 0 (CTCOChannelDecoder::Init @ 0x919c4) */
    if (d->ops.gpio_set(d->ops.ctx, TCO_RESET_GPIO_PIN, 0) != 0) return -1;
    d->ops.sleep_ms(d->ops.ctx, 10);
    if (d->ops.gpio_set(d->ops.ctx, TCO_RESET_GPIO_PIN, 1) != 0) return -1;
    d->ops.sleep_ms(d->ops.ctx, 1);

    for (size_t i = 0; i < sizeof(k_tco_init_table) / sizeof(k_tco_init_table[0]); i++) {
        if (tco_write_reg(d, k_tco_init_table[i].reg, k_tco_init_table[i].val) != 0) {
            return -1;
        }
    }
    return 0;
}

int tco_demod_enable_agc(struct tco_demod *d, bool enable) {
    if (!d || !d->ops.i2c_write) return -1;
    if (enable) {
        if (tco_write_reg(d, 0x04, 0x00) != 0) return -1;
        if (tco_write_reg(d, 0x03, 0x00) != 0) return -1;
        if (tco_write_reg(d, 0x1c, 0x2a) != 0) return -1;
    } else {
        if (tco_write_reg(d, 0x1c, 0x6a) != 0) return -1;
        if (tco_write_reg(d, 0x03, 0x70) != 0) return -1;
        if (tco_write_reg(d, 0x04, 0x20) != 0) return -1;
    }
    return 0;
}

int tco_demod_get_lock_state(struct tco_demod *d, bool *locked_out) {
    if (!d || !d->ops.i2c_read || !locked_out) return -1;
    *locked_out = false;

    uint8_t r80 = 0;
    if (tco_read_regs(d, 0x80, &r80, 1) != 0) return -1;
    if ((r80 & 0x28u) != 0) return 0;

    uint8_t rb0 = 0;
    if (tco_read_regs(d, 0xb0, &rb0, 1) != 0) return -1;
    if ((rb0 & 0x0fu) >= 8u) {
        *locked_out = true;
    }
    return 0;
}

int tco_demod_acquire(struct tco_demod *d, bool *locked_out) {
    if (!d || !d->ops.i2c_write || !d->ops.i2c_read || !d->ops.sleep_ms) return -1;
    if (locked_out) *locked_out = false;

    /* Reset demodulator sequence (0x01 <- 0x40) */
    if (tco_write_reg(d, 0x01, 0x40) != 0) return -1;

    /* Write 9-byte acquisition sync block (reg 0xb2..0xb9) */
    if (d->ops.i2c_write(d->ops.ctx, d->i2c_addr, k_tco_acquire_seq, sizeof(k_tco_acquire_seq)) != 0) {
        return -1;
    }

    /* Poll up to 20 times (100ms interval) matching CTCOChannelDecoder::Aqcuire @ 0x91736 */
    for (int i = 0; i < 20; i++) {
        d->ops.sleep_ms(d->ops.ctx, 100);
        uint8_t r80 = 0;
        if (tco_read_regs(d, 0x80, &r80, 1) != 0) return -1;

        if ((r80 & 0x28u) == 0) {
            uint8_t rb0 = 0;
            if (tco_read_regs(d, 0xb0, &rb0, 1) != 0) return -1;
            if ((rb0 & 0x0fu) >= 8u) {
                if (locked_out) *locked_out = true;
                return 0;
            }
        } else if ((r80 & 0x80u) != 0) {
            /* Early exit when demod reports no signal */
            return 0;
        }
    }
    return 0;
}

uint32_t tco_cn_raw_to_strength(uint32_t raw_cn) {
    /* Matches CTCOChannelDecoder::GetSignalStrength @ 0x9168e */
    for (uint32_t strength = 100; strength >= 1; strength--) {
        uint32_t threshold = k_tco_cn_table[100 - strength];
        if (threshold > raw_cn) {
            return strength;
        }
    }
    return 0;
}

int tco_demod_get_signal_strength(struct tco_demod *d, uint32_t *strength_out, uint32_t *raw_cn_out) {
    if (!d || !strength_out) return -1;
    *strength_out = 0;
    if (raw_cn_out) *raw_cn_out = 0;

    bool locked = false;
    if (tco_demod_get_lock_state(d, &locked) != 0) return -1;
    if (!locked) return 0;

    uint8_t cn_bytes[3] = { 0, 0, 0 };
    if (tco_read_regs(d, 0x8b, cn_bytes, sizeof(cn_bytes)) != 0) return -1;

    /* 24-bit big-endian (driver swaps byte0/byte2 into little-endian uint32) */
    uint32_t raw_cn = ((uint32_t)cn_bytes[0] << 16) |
                      ((uint32_t)cn_bytes[1] << 8)  |
                      (uint32_t)cn_bytes[2];
    if (raw_cn_out) *raw_cn_out = raw_cn;
    *strength_out = tco_cn_raw_to_strength(raw_cn);
    return 0;
}

static uint32_t eval_layer_ber(const uint8_t ber_bytes[3]) {
    uint32_t raw = ((uint32_t)ber_bytes[0] << 16) |
                   ((uint32_t)ber_bytes[1] << 8)  |
                   (uint32_t)ber_bytes[2];
    uint32_t scaled = (uint32_t)(((uint64_t)raw * 10000u) / 0xcc000u);
    if (scaled < 10u) return 100u;
    if (scaled < 52u) return 50u;
    return 0u;
}

int tco_demod_get_signal_quality(struct tco_demod *d, uint32_t *quality_out) {
    if (!d || !quality_out) return -1;
    *quality_out = 0;

    /* Read TMCC modulation info (regs 0xb3..0xb6) */
    uint8_t tmcc[4] = { 0 };
    if (tco_read_regs(d, 0xb3, tmcc, sizeof(tmcc)) != 0) return -1;

    uint32_t q = 0;
    uint8_t ber[3];

    /* Layer A: tmcc[0] >> 5 == 3 (64QAM) -> BER at 0x9d */
    if ((tmcc[0] >> 5) == 3u) {
        if (tco_read_regs(d, 0x9d, ber, sizeof(ber)) != 0) return -1;
        q = eval_layer_ber(ber);
    }
    /* Layer B: tmcc[1] & 0x07 == 3 (64QAM) -> BER at 0xa0 */
    if ((tmcc[1] & 0x07u) == 3u) {
        if (tco_read_regs(d, 0xa0, ber, sizeof(ber)) != 0) return -1;
        q = eval_layer_ber(ber);
    }
    /* Layer C: (tmcc[3] >> 3) & 0x07 == 3 (64QAM) -> BER at 0xa3 */
    if (((tmcc[3] >> 3) & 0x07u) == 3u) {
        if (tco_read_regs(d, 0xa3, ber, sizeof(ber)) != 0) return -1;
        q = eval_layer_ber(ber);
    }

    *quality_out = q;
    return 0;
}
