#include "tda18271_isdbt.h"

#include <string.h>

/*
 * TDA18271C1 initial 39-byte register map (0x00..0x26) extracted from
 * PhilMAS_D05210FC.sys CTDA18271C1::tmInitTuner (VA 0x810aa..0x81134).
 */
static const uint8_t k_tda18271c1_init_regs[39] = {
    0x83, 0x08, 0x80, 0xc6, 0xdf, 0x16, 0x60, 0x80, /* 0x00..0x07 */
    0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, /* 0x08..0x0f */
    0xff, 0x01, 0x84, 0x41, 0x01, 0x84, 0x40, 0x07, /* 0x10..0x17 */
    0x00, 0x00, 0x96, 0x0f, 0xc1, 0x00, 0x8f, 0x00, /* 0x18..0x1f */
    0x00, 0x00, 0x00, 0x20, 0x33, 0x48, 0xb0        /* 0x20..0x26 */
};

/* UHF Main PLL post-divider table from PhilMAS_D05210FC.sys (.data VA 0x126898) */
struct tda_pll_entry {
    uint32_t max_freq_hz;
    uint8_t  pd;
    uint8_t  div;
};

static const struct tda_pll_entry k_main_pll_uhf[] = {
    { 438000000u, 0x29, 18 },
    { 493000000u, 0x28, 16 },
    { 526000000u, 0x1f, 15 },
    { 564000000u, 0x1e, 14 },
    { 607000000u, 0x1d, 13 },
    { 658000000u, 0x1c, 12 },
    { 718000000u, 0x1b, 11 },
    { 790000000u, 0x1a, 10 },
    { 877000000u, 0x19,  9 },
    { 987000000u, 0x18,  8 },
};

/* UHF Gain Taper table from PhilMAS_D05210FC.sys (.data VA 0x1262c0) */
struct tda_u32_u8 {
    uint32_t max_freq_hz;
    uint8_t  val;
};

static const struct tda_u32_u8 k_gain_taper_uhf[] = {
    { 457800000u,  1 }, { 476300000u, 25 }, { 494800000u, 24 },
    { 513300000u, 23 }, { 531800000u, 22 }, { 550300000u, 21 },
    { 568900000u, 20 }, { 587400000u, 19 }, { 605900000u, 18 },
    { 624400000u, 17 }, { 642900000u, 16 }, { 661400000u, 15 },
    { 679900000u, 14 }, { 698400000u, 13 }, { 716900000u, 12 },
    { 735400000u, 11 }, { 753900000u, 10 }, { 772500000u,  9 },
    { 791000000u,  8 }, { 809500000u,  7 }, { 828000000u,  6 },
    { 846500000u,  5 }, { 865000000u,  4 },
};

/* UHF 13..62ch RF tracking filter cap (R_EB1, reg 0x10) from PhilMAS_D05210FC.sys */
static const uint8_t k_rf_cal_uhf[50] = {
    0x14, 0x16, 0x17, 0x18, 0x19, 0x1c, 0x1d, 0x1e, 0x20, 0x22,
    0x23, 0x24, 0x26, 0x28, 0x2a, 0x2b, 0x2d, 0x2f, 0x31, 0x33,
    0x35, 0x37, 0x39, 0x3a, 0x3c, 0x3f, 0x40, 0x43, 0x43, 0x45,
    0x48, 0x49, 0x4b, 0x4e, 0x50, 0x52, 0x55, 0x57, 0x59, 0x5c,
    0x5f, 0x61, 0x64, 0x67, 0x69, 0x6c, 0x70, 0x73, 0x76, 0x79,
};

static int tda_write_regs(struct tda18271_tuner *t, uint8_t start_reg, size_t count) {
    if (!t || !t->ops.i2c_write || start_reg + count > 39) return -1;
    uint8_t buf[40];
    buf[0] = start_reg;
    memcpy(buf + 1, t->regs + start_reg, count);
    return t->ops.i2c_write(t->ops.ctx, t->i2c_addr, buf, count + 1);
}

/*
 * Japanese ISDB-T UHF physical channels 13..62:
 *   f(ch) = 473.142857 MHz + (ch - 13) * 6.0 MHz
 */
int isdbt_uhf_ch_to_freq_hz(int ch, uint32_t *freq_hz_out) {
    if (!freq_hz_out || ch < 13 || ch > 62) return -1;
    *freq_hz_out = 473142857u + (uint32_t)(ch - 13) * 6000000u;
    return 0;
}

int tda18271_probe(struct tda18271_tuner *t, uint8_t *id_reg_out) {
    if (!t || !t->ops.i2c_read) return -1;

    /* TDA18271 I2C reads start at reg 0x00 with no subaddress byte (reg_len=0). */
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));
    if (t->ops.i2c_read(t->ops.ctx, t->i2c_addr, NULL, 0, buf, sizeof(buf)) != 0) {
        /* Fallback for mock backends that expect reg_len=1 */
        uint8_t reg0 = 0x00;
        if (t->ops.i2c_read(t->ops.ctx, t->i2c_addr, &reg0, 1, buf, 1) != 0) {
            return -1;
        }
    }
    memcpy(t->regs, buf, sizeof(buf));
    uint8_t id = buf[0];
    if (id_reg_out) *id_reg_out = id;

    switch (id & 0x7fu) {
    case 0x03:
        t->rev = TDA18271_REV_C1;
        break;
    case 0x04:
        t->rev = TDA18271_REV_C2;
        break;
    default:
        t->rev = TDA18271_REV_UNKNOWN;
        break;
    }
    return 0;
}

int tda18271_init(struct tda18271_tuner *t) {
    if (!t || !t->ops.i2c_write) return -1;
    memcpy(t->regs, k_tda18271c1_init_regs, sizeof(t->regs));

    /* Write initial register map (regs 0x00..0x26) */
    if (tda_write_regs(t, 0x00, 39) != 0) return -1;

    /* Charge pump & RF cal init sequence from PhilMAS_D05210FC.sys (VA 0x81166..0x81239) */
    static const uint8_t eb16_seq[4] = { 0x00, 0x03, 0x43, 0x4c };
    for (size_t i = 0; i < 4; i++) {
        t->regs[0x20] = eb16_seq[i];
        if (tda_write_regs(t, 0x20, 1) != 0) return -1;
    }
    t->regs[0x23] = 0xa0;
    if (tda_write_regs(t, 0x23, 1) != 0) return -1;

    if (t->ops.sleep_ms) t->ops.sleep_ms(t->ops.ctx, 10);
    return 0;
}

int tda18271_set_isdbt_freq(struct tda18271_tuner *t, uint32_t freq_hz) {
    if (!t || !t->ops.i2c_write || freq_hz < 47000000u || freq_hz > 864000000u) {
        return -1;
    }

    /* Ensure register shadow is initialized */
    if (t->regs[0x03] == 0 && t->regs[0x20] == 0) {
        if (tda18271_init(t) != 0) return -1;
    }

    uint32_t if_hz = t->if_freq_hz ? t->if_freq_hz : TDA18271_ISDBT_IF_HZ;
    uint32_t lo_hz = freq_hz + if_hz;

    /* Select UHF Main PLL entry (PhilMAS_D05210FC.sys CalcMainPLL @ VA 0x7f3ca) */
    uint8_t pd = 0x18;
    uint32_t post_div = 8;
    for (size_t i = 0; i < sizeof(k_main_pll_uhf) / sizeof(k_main_pll_uhf[0]); i++) {
        if (lo_hz <= k_main_pll_uhf[i].max_freq_hz) {
            pd = k_main_pll_uhf[i].pd;
            post_div = k_main_pll_uhf[i].div;
            break;
        }
    }

    /* N = ((lo_hz / 1000) * post_div * 128) / 125 */
    uint32_t div = (uint32_t)((((uint64_t)(lo_hz / 1000u) * post_div) << 7) / 125u);

    /* Select UHF gain taper */
    uint8_t gain_taper = 16;
    for (size_t i = 0; i < sizeof(k_gain_taper_uhf) / sizeof(k_gain_taper_uhf[0]); i++) {
        if (freq_hz <= k_gain_taper_uhf[i].max_freq_hz) {
            gain_taper = k_gain_taper_uhf[i].val;
            break;
        }
    }

    /* R_EP1 (0x03): bp_filter = 6 (UHF 457.8..865 MHz) */
    t->regs[0x03] = (uint8_t)((t->regs[0x03] & 0xf8u) | 0x06u);

    /* R_EP2 (0x04): rf_band = 6 (0xc0) | gain_taper */
    t->regs[0x04] = (uint8_t)(0xc0u | (gain_taper & 0x1fu));

    /* R_EP3 (0x05): Normal power mode (SM=0, SM_LT=0, SM_XT=0) + ISDB-T 6 MHz std=0x19 */
    t->regs[0x05] = 0x19u;

    /* R_EP4 (0x06): CAL_MODE=3 (normal), IF_LVL=0 (1.0 Vpp) */
    t->regs[0x06] = 0x60u;

    /* R_EP5 (0x07): normal */
    t->regs[0x07] = 0x80u;

    /* R_MPD (0x0c) & R_MD1..R_MD3 (0x0d..0x0f) */
    t->regs[0x0c] = (uint8_t)((t->regs[0x0c] & 0x80u) | (pd & 0x77u));
    t->regs[0x0d] = (uint8_t)((div >> 16) & 0x7fu);
    t->regs[0x0e] = (uint8_t)((div >> 8)  & 0xffu);
    t->regs[0x0f] = (uint8_t)(div & 0xffu);

    /* R_EB1 (0x10): RF tracking filter capacitance for UHF 13..62ch */
    if (freq_hz >= 470000000u && freq_hz <= 770000000u) {
        size_t idx = (freq_hz > 473142857u) ? (size_t)((freq_hz - 473142857u + 3000000u) / 6000000u) : 0;
        if (idx >= 50) idx = 49;
        t->regs[0x10] = k_rf_cal_uhf[idx];
        if (tda_write_regs(t, 0x10, 1) != 0) return -1;
    }

    /* R_EB21 (0x25): rfagc_top = 0x37 for ISDB-T (VA 0x80eec) */
    t->regs[0x25] = 0x37u;
    if (tda_write_regs(t, 0x25, 1) != 0) return -1;

    /* Write R_EP1..R_EP5 (0x03..0x07) and R_MPD..R_MD3 (0x0c..0x0f) */
    if (tda_write_regs(t, 0x03, 5) != 0) return -1;
    if (tda_write_regs(t, 0x0c, 4) != 0) return -1;

    /* Update R_EB13 (0x1c) / R_EB16 (0x20) to commit PLL */
    t->regs[0x1c] = 0xc1u;
    if (tda_write_regs(t, 0x1c, 1) != 0) return -1;

    if (t->ops.sleep_ms) t->ops.sleep_ms(t->ops.ctx, 10);
    return 0;
}
