#define _POSIX_C_SOURCE 200809L
#include "saa7164_pci.h"
#include "tco_demod.h"
#include "tda18271_isdbt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---- Mock I2C/GPIO backend for offline verification without PCIe hardware ---- */
struct mock_hw {
    uint8_t tco_regs[256];
    uint8_t tda_id;
    int     verbose;
};

static int mock_i2c_write(void *ctx, uint8_t addr, const uint8_t *buf, size_t len) {
    struct mock_hw *m = (struct mock_hw *)ctx;
    if (m->verbose) {
        printf("  [mock] I2C WR addr=0x%02x len=%zu data=", addr, len);
        for (size_t i = 0; i < len; i++) printf("%02x ", buf[i]);
        printf("\n");
    }
    if (addr == TCO_DEFAULT_I2C_ADDR && len >= 2) {
        uint8_t start = buf[0];
        for (size_t i = 1; i < len; i++) {
            m->tco_regs[(uint8_t)(start + i - 1)] = buf[i];
        }
    }
    return 0;
}

static int mock_i2c_read(void *ctx, uint8_t addr, const uint8_t *reg, size_t reg_len,
                         uint8_t *out, size_t out_len) {
    struct mock_hw *m = (struct mock_hw *)ctx;
    if (reg_len == 0) return -1;
    uint8_t r = reg[0];
    if (addr == TDA18271_DEFAULT_I2C_ADDR && r == 0x00 && out_len >= 1) {
        out[0] = m->tda_id;
        return 0;
    }
    for (size_t i = 0; i < out_len; i++) {
        out[i] = m->tco_regs[(uint8_t)(r + i)];
    }
    return 0;
}

static int mock_gpio_set(void *ctx, uint32_t pin, uint32_t value) {
    struct mock_hw *m = (struct mock_hw *)ctx;
    if (m->verbose) {
        printf("  [mock] GPIO pin=%u <- %u\n", pin, value);
    }
    return 0;
}

static void mock_sleep_ms(void *ctx, uint32_t ms) {
    struct mock_hw *m = (struct mock_hw *)ctx;
    if (m->verbose) {
        printf("  [mock] sleep %u ms\n", ms);
    }
}

static int cmd_scan(void) {
    struct saa7164_pci_dev devs[8];
    int n = saa7164_pci_scan(devs, 8);
    if (n < 0) {
        perror("saa7164_pci_scan");
        return 1;
    }
    if (n == 0) {
        printf("No NXP SAA7164 (1131:7164) PCIe devices found.\n");
        return 0;
    }
    for (int i = 0; i < n; i++) {
        const char *label = "Unknown SAA7164";
        if (devs[i].subsys_vendor == SAA7164_SUBSYS_VENDOR_IO) {
            if (devs[i].subsys_device == SAA7164_SUBSYS_DEV_D052) {
                label = "DELL 0RX482 / I-O DATA GV-DTV030";
            } else if (devs[i].subsys_device == SAA7164_SUBSYS_DEV_D048) {
                label = "I-O DATA GV-MVP/HS series";
            }
        }
        printf("%s  %04x:%04x  subsys=%04x:%04x  [%s]\n",
               devs[i].bdf, devs[i].vendor, devs[i].device,
               devs[i].subsys_vendor, devs[i].subsys_device, label);
    }
    return 0;
}

static int cmd_probe(const char *bdf) {
    struct saa7164_pci_dev dev;
    if (saa7164_pci_open(&dev, bdf) != 0) {
        perror("saa7164_pci_open (requires root and enabled PCIe device)");
        return 1;
    }
    saa7164_dump_bar0_status(&dev);

    uint32_t fw_ver = 0;
    if (saa7164_pci_cmd(&dev, 0, SAA_CMD_GET_CUR, SAA_SEL_GET_FW_VERSION,
                        (uint8_t *)&fw_ver, sizeof(fw_ver)) >= 0) {
        printf("\nComRes GET_FW_VERSION: 0x%08x\n", fw_ver);
    }

    struct saa7164_fw_status st;
    memset(&st, 0, sizeof(st));
    if (saa7164_pci_cmd(&dev, 0, SAA_CMD_GET_CUR, SAA_SEL_GET_FW_STATUS,
                        (uint8_t *)&st, sizeof(st)) >= 0) {
        printf("ComRes GET_FW_STATUS: status=%u mode=%u cpu=%uMHz ram=%uMHz heap=%u\n",
               st.status, st.mode, st.cpuclock, st.ramspeed, st.remainheap);
    }

    uint32_t desc_len = 0;
    if (saa7164_pci_cmd(&dev, 0, SAA_CMD_GET_LEN, SAA_SEL_GET_DESCRIPTORS,
                        (uint8_t *)&desc_len, sizeof(desc_len)) >= 0) {
        printf("ComRes GET_DESCRIPTORS len=%u\n", desc_len);
        if (desc_len > 0 && desc_len <= 4096) {
            uint8_t *dbuf = (uint8_t *)calloc(1, desc_len);
            if (dbuf) {
                int got = saa7164_pci_cmd(&dev, 0, SAA_CMD_GET_CUR, SAA_SEL_GET_DESCRIPTORS,
                                          dbuf, (uint16_t)desc_len);
                if (got > 0) {
                    saa7164_dump_descriptors(dbuf, (size_t)got);
                    printf("Raw descriptor hex (%d bytes):\n", got);
                    for (int i = 0; i < got; i++) {
                        if (i % 16 == 0) printf("  %03x:", i);
                        printf(" %02x", dbuf[i]);
                        if (i % 16 == 15 || i + 1 == got) printf("\n");
                    }
                }
                free(dbuf);
            }
        }
    }

    saa7164_pci_close(&dev);
    return 0;
}

static int cmd_mock_tune(int ch) {
    uint32_t freq_hz = 0;
    if (isdbt_uhf_ch_to_freq_hz(ch, &freq_hz) != 0) {
        fprintf(stderr, "Invalid UHF channel %d (expected 13..62)\n", ch);
        return 1;
    }

    struct mock_hw hw;
    memset(&hw, 0, sizeof(hw));
    hw.tda_id = 0x83; /* TDA18271C1 */
    hw.verbose = 1;
    /* Simulated locked demod state (CN raw 0x000030 -> strength ~81, 64QAM BER=0 -> quality 100) */
    hw.tco_regs[0x80] = 0x00;
    hw.tco_regs[0xb0] = 0x08;
    hw.tco_regs[0x8b] = 0x00;
    hw.tco_regs[0x8c] = 0x00;
    hw.tco_regs[0x8d] = 0x30;
    hw.tco_regs[0xb3] = 0x60; /* Layer A = 64QAM (3 << 5) */
    hw.tco_regs[0x9d] = 0x00;
    hw.tco_regs[0x9e] = 0x00;
    hw.tco_regs[0x9f] = 0x05;

    struct saa7164_ops ops = {
        .ctx = &hw,
        .i2c_write = mock_i2c_write,
        .i2c_read  = mock_i2c_read,
        .gpio_set  = mock_gpio_set,
        .sleep_ms  = mock_sleep_ms,
    };

    struct tda18271_tuner tuner = {
        .ops = ops,
        .i2c_addr = TDA18271_DEFAULT_I2C_ADDR,
        .if_freq_hz = TDA18271_ISDBT_IF_HZ,
    };
    struct tco_demod demod = {
        .ops = ops,
        .i2c_addr = TCO_DEFAULT_I2C_ADDR,
    };

    printf("Mock MOONFISH tune: UHF %dch (%u Hz)\n", ch, freq_hz);
    uint8_t id = 0;
    tda18271_probe(&tuner, &id);
    printf("TDA18271 probe: reg0=0x%02x rev=%d\n", id, (int)tuner.rev);

    tco_demod_init(&demod);
    tco_demod_enable_agc(&demod, true);
    tda18271_set_isdbt_freq(&tuner, freq_hz);

    bool locked = false;
    tco_demod_acquire(&demod, &locked);

    uint32_t strength = 0, raw_cn = 0, quality = 0;
    tco_demod_get_signal_strength(&demod, &strength, &raw_cn);
    tco_demod_get_signal_quality(&demod, &quality);

    printf("Result: locked=%d strength=%u/100 (raw_cn=0x%06x) quality=%u/100\n",
           locked ? 1 : 0, strength, raw_cn, quality);
    return 0;
}

/* ---- Live PCIe backend for DELL 0RX482 ----
 * unit 5 = CTCOChannelDecoder (I2C 0x20).
 * TDA18271 (I2C 0xC0) is behind CTCOChannelDecoder's 0xFE I2C repeater
 * (verified from PhilMAS_D05210FC.sys 0x91312 / 0x91376):
 *   Write: unit 5, reg=0xFE, data={ 0xC0, buf[0..len-1] }
 *   Read:  unit 5, reg={ 0xFE, 0xC1, ... }, data_len=out_len
 */
static int pci_i2c_write(void *ctx, uint8_t addr, const uint8_t *buf, size_t len) {
    struct saa7164_pci_dev *dev = (struct saa7164_pci_dev *)ctx;
    if (len < 1 || len > 230) return -1;
    if (addr == TDA18271_DEFAULT_I2C_ADDR) {
        uint8_t rep[232];
        rep[0] = addr; /* 0xC0 */
        memcpy(rep + 1, buf, len);
        return saa7164_pci_i2c_write(dev, 5, 0xFE, rep, len + 1);
    }
    return saa7164_pci_i2c_write(dev, 5, buf[0], buf + 1, len - 1);
}

static int pci_i2c_read(void *ctx, uint8_t addr, const uint8_t *reg, size_t reg_len,
                        uint8_t *out, size_t out_len) {
    struct saa7164_pci_dev *dev = (struct saa7164_pci_dev *)ctx;
    if (addr == TDA18271_DEFAULT_I2C_ADDR) {
        uint8_t rep[18];
        if (reg_len > 14) return -1;
        rep[0] = 0xFE;
        rep[1] = (uint8_t)(addr | 0x01u); /* 0xC1 */
        if (reg_len > 0 && reg) memcpy(rep + 2, reg, reg_len);
        return saa7164_pci_i2c_read_ex(dev, 5, rep, 2 + reg_len, out, out_len);
    }
    if (reg_len < 1) return -1;
    return saa7164_pci_i2c_read_ex(dev, 5, reg, reg_len, out, out_len);
}

static int pci_gpio_set(void *ctx, uint32_t pin, uint32_t value) {
    struct saa7164_pci_dev *dev = (struct saa7164_pci_dev *)ctx;
    /* Try unit 5 first, fall back to unit 3 if needed */
    if (saa7164_pci_gpio_set(dev, 5, pin, (uint8_t)value) == 0) return 0;
    return saa7164_pci_gpio_set(dev, 3, pin, (uint8_t)value);
}

static void pci_sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    struct timespec ts = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}

static int cmd_tune(const char *bdf, int ch) {
    uint32_t freq_hz = 0;
    if (isdbt_uhf_ch_to_freq_hz(ch, &freq_hz) != 0) {
        fprintf(stderr, "Invalid UHF channel %d (expected 13..62)\n", ch);
        return 1;
    }

    struct saa7164_pci_dev dev;
    if (saa7164_pci_open(&dev, bdf) != 0) {
        perror("saa7164_pci_open");
        return 1;
    }

    /* Check unit 18 (0xF4) ISDBCASProp::GetCardStatus (SET_CUR sel 0x1f) */
    uint32_t card_status = 0;
    int cs = saa7164_pci_cmd(&dev, 18, SAA_CMD_SET_CUR, 0x1f,
                             (uint8_t *)&card_status, sizeof(card_status));
    printf("unit 18 GetCardStatus (sel=0x1f): ret=%d status=%u\n", cs, card_status);

    struct saa7164_ops ops = {
        .ctx       = &dev,
        .i2c_write = pci_i2c_write,
        .i2c_read  = pci_i2c_read,
        .gpio_set  = pci_gpio_set,
        .sleep_ms  = pci_sleep_ms,
    };
    struct tda18271_tuner tuner = {
        .ops        = ops,
        .i2c_addr   = TDA18271_DEFAULT_I2C_ADDR,
        .if_freq_hz = TDA18271_ISDBT_IF_HZ,
    };
    struct tco_demod demod = {
        .ops      = ops,
        .i2c_addr = TCO_DEFAULT_I2C_ADDR,
    };

    printf("Live MOONFISH tune on %s: UHF %dch (%u Hz)\n", bdf, ch, freq_hz);
    if (tco_demod_init(&demod) != 0) {
        fprintf(stderr, "CTCOChannelDecoder::Init failed\n");
    } else {
        printf("CTCOChannelDecoder::Init (unit 5 / 0x20) OK\n");
    }

    uint8_t tda_id = 0;
    if (tda18271_probe(&tuner, &tda_id) == 0) {
        printf("TDA18271 (unit 4 / 0xc0) probe OK: reg0=0x%02x rev=%d\n", tda_id, (int)tuner.rev);
    } else {
        printf("TDA18271 (unit 4 / 0xc0) probe FAILED\n");
    }

    if (tda18271_init(&tuner) == 0) {
        printf("TDA18271 init OK\n");
    } else {
        fprintf(stderr, "TDA18271 init FAILED\n");
    }

    (void)tco_demod_enable_agc(&demod, true);
    if (tda18271_set_isdbt_freq(&tuner, freq_hz) == 0) {
        printf("TDA18271 set_isdbt_freq OK (R_MPD=0x%02x R_MD=%02x%02x%02x)\n",
               tuner.regs[0x0c], tuner.regs[0x0d], tuner.regs[0x0e], tuner.regs[0x0f]);
    } else {
        fprintf(stderr, "TDA18271 set_isdbt_freq FAILED\n");
    }

    uint8_t tda_status[16] = { 0 };
    uint8_t rep_rd[2] = { 0xFE, 0xC1 };
    if (saa7164_pci_i2c_read_ex(&dev, 5, rep_rd, 2, tda_status, sizeof(tda_status)) == 0) {
        printf("TDA18271 regs 0x00..0x0f:");
        for (int i = 0; i < 16; i++) printf(" %02x", tda_status[i]);
        printf("\n");
    }

    bool locked = false;
    (void)tco_demod_acquire(&demod, &locked);
    uint8_t r80 = 0xff, rb0 = 0xff;
    (void)saa7164_pci_i2c_read(&dev, 5, 0x80, &r80, 1);
    (void)saa7164_pci_i2c_read(&dev, 5, 0xb0, &rb0, 1);
    uint32_t strength = 0, raw_cn = 0, quality = 0;
    (void)tco_demod_get_signal_strength(&demod, &strength, &raw_cn);
    (void)tco_demod_get_signal_quality(&demod, &quality);

    printf("Demod raw: r80=0x%02x rb0=0x%02x\n", r80, rb0);
    printf("Result: locked=%d strength=%u/100 (raw_cn=0x%06x) quality=%u/100\n",
           locked ? 1 : 0, strength, raw_cn, quality);

    saa7164_pci_close(&dev);
    return 0;
}

static void dump_bar_range(const struct saa7164_pci_dev *dev, uint32_t start, uint32_t end) {
    for (uint32_t off = start; off < end; off += 16) {
        printf("  %06x: %08x %08x %08x %08x\n",
               off,
               saa7164_readl(dev, off),
               saa7164_readl(dev, off + 4),
               saa7164_readl(dev, off + 8),
               saa7164_readl(dev, off + 12));
    }
}

static void dump_fw_debug(struct saa7164_pci_dev *dev) {
    for (int i = 0; i < 32; i++) {
        uint8_t dbg_buf[260];
        memset(dbg_buf, 0, sizeof(dbg_buf));
        int r = saa7164_pci_cmd(dev, 0, SAA_CMD_GET_CUR, 0x0c, dbg_buf, sizeof(dbg_buf));
        if (r < 4) break;
        uint32_t res = 0;
        memcpy(&res, dbg_buf, 4);
        if (res != 0) break;
        dbg_buf[259] = '\0';
        printf("  [fw-dbg] %s\n", (const char *)(dbg_buf + 4));
    }
}

static int cmd_port_check(const char *bdf) {
    struct saa7164_pci_dev dev;
    if (saa7164_pci_open(&dev, bdf) != 0) {
        perror("saa7164_pci_open");
        return 1;
    }

    printf("=== initial fw debug ===\n");
    dump_fw_debug(&dev);

    printf("=== unit 8 (TS DMA port) BAR0+0x2002c0 BEFORE ACQUIRE ===\n");
    dump_bar_range(&dev, 0x2002c0, 0x200300);

    uint8_t state = 0xff;
    int r = saa7164_pci_cmd(&dev, 8, SAA_CMD_GET_CUR, 0x03, &state, 1);
    printf("unit 8 GET_CUR StateControl (sel=0x03): ret=%d state=%u\n", r, state);

    uint8_t s = 1;
    r = saa7164_pci_cmd(&dev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
    printf("unit 8 SET_CUR ACQUIRE(1): ret=%d\n", r);
    printf("=== unit 8 BAR0+0x2002c0 AFTER ACQUIRE ===\n");
    dump_bar_range(&dev, 0x2002c0, 0x200300);
    dump_fw_debug(&dev);

    s = 2;
    r = saa7164_pci_cmd(&dev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
    printf("unit 8 SET_CUR PAUSE(2): ret=%d\n", r);
    dump_fw_debug(&dev);

    s = 3;
    r = saa7164_pci_cmd(&dev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
    printf("unit 8 SET_CUR RUN(3): ret=%d\n", r);
    dump_fw_debug(&dev);

    s = 1;
    r = saa7164_pci_cmd(&dev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
    printf("unit 8 SET_CUR ACQUIRE(1): ret=%d\n", r);
    s = 0;
    r = saa7164_pci_cmd(&dev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
    printf("unit 8 SET_CUR STOP(0): ret=%d\n", r);

    uint32_t card_status = 0;
    r = saa7164_pci_cmd(&dev, 18, SAA_CMD_SET_CUR, 0x1f,
                        (uint8_t *)&card_status, sizeof(card_status));
    printf("unit 18 GetCardStatus (sel=0x1f): ret=%d status=%u\n", r, card_status);

    uint8_t card_info[262];
    memset(card_info, 0, sizeof(card_info));
    card_info[8]  = 1;
    card_info[16] = 8;
    card_info[17] = 1;
    card_info[24] = 1;
    r = saa7164_pci_cmd(&dev, 18, SAA_CMD_SET_CUR, 0x1e, card_info, sizeof(card_info));
    printf("unit 18 GetCardInfo 262B (sel=0x1e): ret=%d\n", r);
    dump_fw_debug(&dev);

    uint32_t drm_init = 0;
    r = saa7164_pci_cmd(&dev, 18, SAA_CMD_GET_CUR, 0x01,
                        (uint8_t *)&drm_init, sizeof(drm_init));
    printf("unit 18 GET_CUR sel=0x01: ret=%d val=0x%08x\n", r, drm_init);

    saa7164_pci_close(&dev);
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s scan                Scan PCIe bus for SAA7164 (1131:7164)\n"
            "  %s probe <bdf>         Dump BAR0 & ComRes descriptors (e.g. 0000:06:00.0)\n"
            "  %s tune <bdf> <ch>     Live MOONFISH init & tune on UHF 13..62\n"
            "  %s port-check <bdf>    Inspect unit 8 DMA hwcfg & StateControl\n"
            "  %s mock-tune <ch>      Dry-run MOONFISH on UHF 13..62\n",
            prog, prog, prog, prog, prog);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage(argv[0]);
        return 1;
    }
    if (strcmp(argv[1], "scan") == 0) {
        return cmd_scan();
    }
    if (strcmp(argv[1], "probe") == 0 && argc >= 3) {
        return cmd_probe(argv[2]);
    }
    if (strcmp(argv[1], "tune") == 0 && argc >= 4) {
        return cmd_tune(argv[2], atoi(argv[3]));
    }
    if (strcmp(argv[1], "port-check") == 0 && argc >= 3) {
        return cmd_port_check(argv[2]);
    }
    if (strcmp(argv[1], "mock-tune") == 0 && argc >= 3) {
        return cmd_mock_tune(atoi(argv[2]));
    }
    usage(argv[0]);
    return 1;
}
