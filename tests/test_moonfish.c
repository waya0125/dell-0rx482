#include "saa7164_pci.h"
#include "tco_demod.h"
#include "tda18271_isdbt.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

struct test_bus {
    uint8_t  regs[256];
    uint8_t  tda_id;
    int      write_count;
    uint8_t  last_wr_buf[16];
    size_t   last_wr_len;
    int      gpio_events[8];
    int      gpio_count;
    uint32_t total_sleep_ms;
    int      poll_unlock_until;
    int      read_r80_count;
};

static int tb_i2c_write(void *ctx, uint8_t addr, const uint8_t *buf, size_t len) {
    struct test_bus *tb = (struct test_bus *)ctx;
    (void)addr;
    tb->write_count++;
    tb->last_wr_len = len < sizeof(tb->last_wr_buf) ? len : sizeof(tb->last_wr_buf);
    memcpy(tb->last_wr_buf, buf, tb->last_wr_len);
    if (len >= 2) {
        uint8_t start = buf[0];
        for (size_t i = 1; i < len; i++) {
            tb->regs[(uint8_t)(start + i - 1)] = buf[i];
        }
    }
    return 0;
}

static int tb_i2c_read(void *ctx, uint8_t addr, const uint8_t *reg, size_t reg_len,
                       uint8_t *out, size_t out_len) {
    struct test_bus *tb = (struct test_bus *)ctx;
    if (reg_len == 0 && addr == TDA18271_DEFAULT_I2C_ADDR) {
        if (out_len > 0) out[0] = tb->tda_id;
        for (size_t i = 1; i < out_len; i++) out[i] = tb->regs[i];
        return 0;
    }
    assert(reg_len == 1);
    uint8_t r = reg[0];
    if (addr == TDA18271_DEFAULT_I2C_ADDR && r == 0x00) {
        out[0] = tb->tda_id;
        return 0;
    }
    if (r == 0x80) {
        tb->read_r80_count++;
        if (tb->read_r80_count <= tb->poll_unlock_until) {
            out[0] = 0x20; /* unlocked */
            return 0;
        }
    }
    for (size_t i = 0; i < out_len; i++) {
        out[i] = tb->regs[(uint8_t)(r + i)];
    }
    return 0;
}

static int tb_gpio_set(void *ctx, uint32_t pin, uint32_t value) {
    struct test_bus *tb = (struct test_bus *)ctx;
    assert(pin == TCO_RESET_GPIO_PIN);
    if (tb->gpio_count < 8) {
        tb->gpio_events[tb->gpio_count++] = (int)value;
    }
    return 0;
}

static void tb_sleep_ms(void *ctx, uint32_t ms) {
    struct test_bus *tb = (struct test_bus *)ctx;
    tb->total_sleep_ms += ms;
}

static struct saa7164_ops make_ops(struct test_bus *tb) {
    struct saa7164_ops ops = {
        .ctx       = tb,
        .i2c_write = tb_i2c_write,
        .i2c_read  = tb_i2c_read,
        .gpio_set  = tb_gpio_set,
        .sleep_ms  = tb_sleep_ms,
    };
    return ops;
}

static void test_init_and_agc(void) {
    struct test_bus tb;
    memset(&tb, 0, sizeof(tb));
    struct tco_demod d = { .ops = make_ops(&tb), .i2c_addr = TCO_DEFAULT_I2C_ADDR };

    assert(tco_demod_init(&d) == 0);
    assert(tb.gpio_count == 2);
    assert(tb.gpio_events[0] == 0 && tb.gpio_events[1] == 1);
    assert(tb.total_sleep_ms == 11);
    assert(tb.write_count == 25);
    assert(tb.regs[0x13] == 0x3e);
    assert(tb.regs[0x1c] == 0x2a);
    assert(tb.regs[0xef] == 0x00);

    assert(tco_demod_enable_agc(&d, false) == 0);
    assert(tb.regs[0x1c] == 0x6a && tb.regs[0x03] == 0x70 && tb.regs[0x04] == 0x20);

    assert(tco_demod_enable_agc(&d, true) == 0);
    assert(tb.regs[0x1c] == 0x2a && tb.regs[0x03] == 0x00 && tb.regs[0x04] == 0x00);
}

static void test_acquire_and_lock(void) {
    struct test_bus tb;
    memset(&tb, 0, sizeof(tb));
    tb.regs[0x80] = 0x00;
    tb.regs[0xb0] = 0x09;
    tb.poll_unlock_until = 2; /* locks on 3rd poll */

    struct tco_demod d = { .ops = make_ops(&tb), .i2c_addr = TCO_DEFAULT_I2C_ADDR };
    bool locked = false;
    assert(tco_demod_acquire(&d, &locked) == 0);
    assert(locked == true);
    assert(tb.read_r80_count == 3);
    assert(tb.total_sleep_ms == 300);
    assert(tb.regs[0x01] == 0x40);
    assert(tb.regs[0xb2] == 0x3d && tb.regs[0xb9] == 0xfc);

    /* Early abort when bit7 (0x80) is set */
    memset(&tb, 0, sizeof(tb));
    tb.regs[0x80] = 0xa8;
    locked = true;
    assert(tco_demod_acquire(&d, &locked) == 0);
    assert(locked == false);
    assert(tb.read_r80_count == 1);
}

static void test_cn_and_quality(void) {
    assert(tco_cn_raw_to_strength(0x000000) == 100);
    assert(tco_cn_raw_to_strength(0x000015) == 100);
    assert(tco_cn_raw_to_strength(0x000016) == 99);
    assert(tco_cn_raw_to_strength(0x9534ff) == 1);
    assert(tco_cn_raw_to_strength(0x953500) == 0);

    struct test_bus tb;
    memset(&tb, 0, sizeof(tb));
    tb.regs[0x80] = 0x00;
    tb.regs[0xb0] = 0x08;
    tb.regs[0x8b] = 0x00;
    tb.regs[0x8c] = 0x00;
    tb.regs[0x8d] = 0x15;
    tb.regs[0xb3] = 0x60; /* Layer A = 64QAM */
    tb.regs[0x9d] = 0x00;
    tb.regs[0x9e] = 0x00;
    tb.regs[0x9f] = 0x10; /* scaled = 16 * 10000 / 835584 = 0 < 10 -> 100 */

    struct tco_demod d = { .ops = make_ops(&tb), .i2c_addr = TCO_DEFAULT_I2C_ADDR };
    uint32_t strength = 0, raw_cn = 0, quality = 0;
    assert(tco_demod_get_signal_strength(&d, &strength, &raw_cn) == 0);
    assert(raw_cn == 0x15 && strength == 100);

    assert(tco_demod_get_signal_quality(&d, &quality) == 0);
    assert(quality == 100);

    /* Higher BER -> quality 50 */
    tb.regs[0x9d] = 0x00;
    tb.regs[0x9e] = 0x0a;
    tb.regs[0x9f] = 0x00; /* 2560 * 10000 / 835584 = 30 -> 50 */
    assert(tco_demod_get_signal_quality(&d, &quality) == 0);
    assert(quality == 50);
}

static void test_tuner_and_channel(void) {
    uint32_t f = 0;
    assert(isdbt_uhf_ch_to_freq_hz(12, &f) != 0);
    assert(isdbt_uhf_ch_to_freq_hz(13, &f) == 0 && f == 473142857u);
    assert(isdbt_uhf_ch_to_freq_hz(25, &f) == 0 && f == 545142857u);
    assert(isdbt_uhf_ch_to_freq_hz(62, &f) == 0 && f == 767142857u);
    assert(isdbt_uhf_ch_to_freq_hz(63, &f) != 0);

    struct test_bus tb;
    memset(&tb, 0, sizeof(tb));
    tb.tda_id = 0x83;
    struct tda18271_tuner t = {
        .ops = make_ops(&tb),
        .i2c_addr = TDA18271_DEFAULT_I2C_ADDR,
        .if_freq_hz = TDA18271_ISDBT_IF_HZ,
    };
    uint8_t id = 0;
    assert(tda18271_probe(&t, &id) == 0);
    assert(id == 0x83 && t.rev == TDA18271_REV_C1);
    assert(tda18271_init(&t) == 0);
    assert(tda18271_set_isdbt_freq(&t, 545142857u) == 0);
    /* LO = 549.142857 MHz -> pd=0x1e & 0x77 = 0x16 (div=14), R_EP3=0x19 */
    assert(tb.regs[0x05] == 0x19);
    assert(tb.regs[0x0c] == 0x16);
    assert(tb.regs[0x25] == 0x37);
}

int main(void) {
    test_init_and_agc();
    test_acquire_and_lock();
    test_cn_and_quality();
    test_tuner_and_channel();
    printf("All MOONFISH unit tests passed.\n");
    return 0;
}
