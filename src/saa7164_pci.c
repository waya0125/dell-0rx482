#define _POSIX_C_SOURCE 200809L
#include "saa7164_pci.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void sleep_us(long us) {
    struct timespec ts = { us / 1000000L, (us % 1000000L) * 1000L };
    nanosleep(&ts, NULL);
}

static int read_hex_u16(const char *path, uint16_t *out) {
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    unsigned int val = 0;
    int ok = (fscanf(fp, "%x", &val) == 1);
    fclose(fp);
    if (!ok) return -1;
    *out = (uint16_t)val;
    return 0;
}

int saa7164_pci_scan(struct saa7164_pci_dev *out, size_t max_devs) {
    DIR *dir = opendir("/sys/bus/pci/devices");
    if (!dir) return -1;

    size_t count = 0;
    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL && count < max_devs) {
        if (ent->d_name[0] == '.') continue;
        if (strlen(ent->d_name) >= sizeof(out[count].bdf)) continue;

        char path[512];
        uint16_t ven = 0, dev = 0, sven = 0, sdev = 0;
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.31s/vendor", ent->d_name);
        if (read_hex_u16(path, &ven) != 0 || ven != SAA7164_PCI_VENDOR_NXP) continue;

        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.31s/device", ent->d_name);
        if (read_hex_u16(path, &dev) != 0 || dev != SAA7164_PCI_DEVICE_7164) continue;

        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.31s/subsystem_vendor", ent->d_name);
        (void)read_hex_u16(path, &sven);
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%.31s/subsystem_device", ent->d_name);
        (void)read_hex_u16(path, &sdev);

        memset(&out[count], 0, sizeof(out[count]));
        snprintf(out[count].bdf, sizeof(out[count].bdf), "%.31s", ent->d_name);
        out[count].vendor = ven;
        out[count].device = dev;
        out[count].subsys_vendor = sven;
        out[count].subsys_device = sdev;
        out[count].bar0_fd = -1;
        count++;
    }
    closedir(dir);
    return (int)count;
}

int saa7164_pci_open(struct saa7164_pci_dev *dev, const char *bdf) {
    char path[256];
    memset(dev, 0, sizeof(*dev));
    snprintf(dev->bdf, sizeof(dev->bdf), "%s", bdf);
    dev->bar0_fd = -1;

    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/vendor", bdf);
    if (read_hex_u16(path, &dev->vendor) != 0) return -1;
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/device", bdf);
    if (read_hex_u16(path, &dev->device) != 0) return -1;
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/subsystem_vendor", bdf);
    (void)read_hex_u16(path, &dev->subsys_vendor);
    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/subsystem_device", bdf);
    (void)read_hex_u16(path, &dev->subsys_device);

    snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/resource0", bdf);
    int fd = open(path, O_RDWR | O_SYNC);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0) {
        close(fd);
        return -1;
    }

    void *map = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }

    dev->bar0_fd = fd;
    dev->bar0 = (volatile uint8_t *)map;
    dev->bar0_size = (size_t)st.st_size;
    return 0;
}

void saa7164_pci_close(struct saa7164_pci_dev *dev) {
    if (!dev) return;
    if (dev->bar0 && dev->bar0_size > 0) {
        munmap((void *)dev->bar0, dev->bar0_size);
        dev->bar0 = NULL;
        dev->bar0_size = 0;
    }
    if (dev->bar0_fd >= 0) {
        close(dev->bar0_fd);
        dev->bar0_fd = -1;
    }
}

uint32_t saa7164_readl(const struct saa7164_pci_dev *dev, uint32_t offset) {
    if (!dev || !dev->bar0 || offset + 4 > dev->bar0_size) return 0xFFFFFFFFu;
    const volatile uint32_t *p = (const volatile uint32_t *)(dev->bar0 + offset);
    return *p;
}

static void saa7164_writel(struct saa7164_pci_dev *dev, uint32_t offset, uint32_t val) {
    if (!dev || !dev->bar0 || offset + 4 > dev->bar0_size) return;
    volatile uint32_t *p = (volatile uint32_t *)(dev->bar0 + offset);
    *p = val;
}

static void ring_write(volatile uint8_t *ring, uint32_t ring_sz, uint32_t *wp,
                       const uint8_t *src, size_t n) {
    for (size_t i = 0; i < n; i++) {
        ring[*wp] = src[i];
        *wp = (*wp + 1u) % ring_sz;
    }
}

static void ring_read(const volatile uint8_t *ring, uint32_t ring_sz, uint32_t *rp,
                      uint8_t *dst, size_t n) {
    for (size_t i = 0; i < n; i++) {
        dst[i] = ring[*rp];
        *rp = (*rp + 1u) % ring_sz;
    }
}

int saa7164_pci_cmd(struct saa7164_pci_dev *dev,
                    uint8_t unit_id, uint32_t command, uint16_t selector,
                    uint8_t *buf, uint16_t len) {
    if (!dev || !dev->bar0 || dev->bar0_size < 0x3000) return -1;

    /* Locate CommandRing / ResponseRing from BAR0 interface descriptor (at 0x22) */
    uint8_t bar_loc = dev->bar0[0x22 + 9]; /* tmComResInterfaceDescr.BARLocation */
    uint32_t cmd_ring_off  = saa7164_readl(dev, bar_loc + 0);
    uint32_t resp_ring_off = saa7164_readl(dev, bar_loc + 8);
    uint32_t swp_off = (uint32_t)bar_loc + 16;
    uint32_t gwp_off = (uint32_t)bar_loc + 24;
    uint32_t grp_off = (uint32_t)bar_loc + 28;
    const uint32_t ring_sz = 0x1000;

    if (cmd_ring_off + ring_sz > dev->bar0_size || resp_ring_off + ring_sz > dev->bar0_size) {
        fprintf(stderr, "Invalid ring offsets: cmd=0x%x resp=0x%x (bar_loc=0x%x)\n",
                cmd_ring_off, resp_ring_off, bar_loc);
        return -1;
    }

    /* Flush any stale responses */
    saa7164_writel(dev, grp_off, saa7164_readl(dev, gwp_off));

    static uint8_t seq = 1;
    uint8_t my_seq = seq++;
    if (seq == 0) seq = 1;

    /* Split send into <=256B chunks using SAA_CMDFLAG_CONTINUE (0x10) */
    const uint16_t max_chunk = 256;
    uint16_t sent = 0;
    do {
        uint16_t rem = (uint16_t)(len - sent);
        uint16_t chunk = (rem > max_chunk) ? max_chunk : rem;
        uint8_t flags = SAA_FLAG_CMD_INTERRUPT | ((rem > max_chunk) ? 0x10u : 0u);

        struct saa7164_comres_hdr hdr;
        hdr.id              = unit_id;
        hdr.flags           = flags;
        hdr.size            = chunk;
        hdr.command         = command;
        hdr.controlselector = selector;
        hdr.seqno           = my_seq;

        uint32_t swp = saa7164_readl(dev, swp_off);
        ring_write(dev->bar0 + cmd_ring_off, ring_sz, &swp, (const uint8_t *)&hdr, sizeof(hdr));
        if (chunk > 0) {
            if (buf) {
                ring_write(dev->bar0 + cmd_ring_off, ring_sz, &swp, buf + sent, chunk);
            } else {
                uint8_t zeros[256];
                memset(zeros, 0, chunk);
                ring_write(dev->bar0 + cmd_ring_off, ring_sz, &swp, zeros, chunk);
            }
        }
        __sync_synchronize();
        saa7164_writel(dev, swp_off, swp);
        sent = (uint16_t)(sent + chunk);
    } while (sent < len);

    /* Collect split responses while PVC_RESPONSEFLAG_CONTINUED (0x10) is set */
    uint16_t recvd = 0;
    for (;;) {
        int got_chunk = 0;
        for (int t = 0; t < 200; t++) {
            uint32_t gwp = saa7164_readl(dev, gwp_off);
            uint32_t grp = saa7164_readl(dev, grp_off);
            uint32_t avail = (gwp >= grp) ? (gwp - grp) : (ring_sz - grp + gwp);
            if (avail >= sizeof(struct saa7164_comres_hdr)) {
                struct saa7164_comres_hdr rhdr;
                ring_read(dev->bar0 + resp_ring_off, ring_sz, &grp, (uint8_t *)&rhdr, sizeof(rhdr));
                if (rhdr.size > 0) {
                    for (int w = 0; w < 50; w++) {
                        gwp = saa7164_readl(dev, gwp_off);
                        uint32_t rem_avail = (gwp >= grp) ? (gwp - grp) : (ring_sz - grp + gwp);
                        if (rem_avail >= rhdr.size) break;
                        sleep_us(1000);
                    }
                    for (uint16_t k = 0; k < rhdr.size; k++) {
                        uint8_t b = 0;
                        ring_read(dev->bar0 + resp_ring_off, ring_sz, &grp, &b, 1);
                        if (buf && recvd < len) buf[recvd] = b;
                        recvd++;
                    }
                }
                __sync_synchronize();
                saa7164_writel(dev, grp_off, grp);
                if (rhdr.flags & SAA_FLAG_RESP_ERROR) {
                    fprintf(stderr, "SAA7164 cmd error: unit=%u sel=0x%x flags=0x%02x\n",
                            unit_id, selector, rhdr.flags);
                    return -2;
                }
                got_chunk = 1;
                if (!(rhdr.flags & 0x10u)) {
                    return (int)recvd;
                }
                break;
            }
            sleep_us(5000);
        }
        if (!got_chunk) {
            fprintf(stderr, "SAA7164 cmd timeout: unit=%u sel=0x%x recvd=%u/%u\n",
                    unit_id, selector, recvd, len);
            return -3;
        }
    }
}

int saa7164_pci_i2c_write(struct saa7164_pci_dev *dev, uint8_t unit_id,
                          uint8_t reg, const uint8_t *data, size_t len) {
    if (!dev || len > 240) return -1;
    uint8_t len_buf[2] = { 0, 0 };
    if (saa7164_pci_cmd(dev, unit_id, SAA_CMD_GET_LEN, 0x00, len_buf, sizeof(len_buf)) < 0) {
        return -1;
    }
    uint16_t sz = (uint16_t)(len_buf[0] | ((uint16_t)len_buf[1] << 8));
    if (sz == 0 || sz > 256) sz = 256;

    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    uint32_t reg_len = 1;
    uint32_t data_len = (uint32_t)len;
    memcpy(buf + 0, &reg_len, 4);
    memcpy(buf + 4, &data_len, 4);
    buf[8] = reg;
    if (len > 0 && data) memcpy(buf + 9, data, len);

    return (saa7164_pci_cmd(dev, unit_id, SAA_CMD_SET_CUR, 0x00, buf, sz) >= 0) ? 0 : -1;
}

int saa7164_pci_i2c_read_ex(struct saa7164_pci_dev *dev, uint8_t unit_id,
                            const uint8_t *reg, size_t reg_len,
                            uint8_t *out, size_t len) {
    if (!dev || !out || reg_len > 16 || len > 220) return -1;
    uint8_t len_buf[2] = { 0, 0 };
    if (saa7164_pci_cmd(dev, unit_id, SAA_CMD_GET_LEN, 0x00, len_buf, sizeof(len_buf)) < 0) {
        return -1;
    }
    uint16_t sz = (uint16_t)(len_buf[0] | ((uint16_t)len_buf[1] << 8));
    if (sz == 0 || sz > 256) sz = 256;

    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    uint32_t rlen = (uint32_t)reg_len;
    uint32_t dlen = (uint32_t)len;
    memcpy(buf + 0, &rlen, 4);
    memcpy(buf + 4, &dlen, 4);
    if (reg_len > 0 && reg) memcpy(buf + 8, reg, reg_len);

    int got = saa7164_pci_cmd(dev, unit_id, SAA_CMD_GET_CUR, 0x00, buf, sz);
    if (got < (int)(8 + reg_len + len)) return -1;
    memcpy(out, buf + 8 + reg_len, len);
    return 0;
}

int saa7164_pci_i2c_read(struct saa7164_pci_dev *dev, uint8_t unit_id,
                         uint8_t reg, uint8_t *out, size_t len) {
    return saa7164_pci_i2c_read_ex(dev, unit_id, &reg, 1, out, len);
}

int saa7164_pci_gpio_set(struct saa7164_pci_dev *dev, uint8_t unit_id,
                         uint32_t pin, uint8_t value) {
    uint8_t buf[5];
    memcpy(buf, &pin, 4);
    buf[4] = value;
    return (saa7164_pci_cmd(dev, unit_id, SAA_CMD_SET_CUR, 0x01, buf, sizeof(buf)) >= 0) ? 0 : -1;
}

void saa7164_dump_bar0_status(const struct saa7164_pci_dev *dev) {
    printf("PCI %s (%04x:%04x subsys %04x:%04x) BAR0 size=%zu\n",
           dev->bdf, dev->vendor, dev->device,
           dev->subsys_vendor, dev->subsys_device, dev->bar0_size);
    printf("  DEVICE_VERSION        (0x30): 0x%08x\n", saa7164_readl(dev, SAA_REG_DEVICE_VERSION));
    printf("  BOOTLOADER_ERR_FLAGS  (0x44): 0x%08x\n", saa7164_readl(dev, SAA_REG_BOOTLOADERERROR_FLAGS));
    printf("  2ND_VERSION           (0x50): 0x%08x\n", saa7164_readl(dev, SAA_REG_2ND_VERSION));
    printf("  2ND_STAGE_ERR_FLAGS   (0x64): 0x%08x\n", saa7164_readl(dev, SAA_REG_SECONDSTAGEERROR_FLAGS));
    printf("  DEADLOCK_DETECTED     (0x6C): 0x%08x\n", saa7164_readl(dev, SAA_REG_DEADLOCK_DETECTED));
    printf("  SYSINIT_STATUS        (0x70): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_STATUS));
    printf("  SYSINIT_MODE          (0x74): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_MODE));
    printf("  SYSINIT_SPEC          (0x78): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_SPEC));
    printf("  SYSINIT_INST          (0x7C): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_INST));
    printf("  SYSINIT_CPULOAD       (0x80): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_CPULOAD));
    printf("  SYSINIT_REMAINHEAP    (0x84): 0x%08x\n", saa7164_readl(dev, SAA_REG_SYSINIT_REMAINHEAP));
    printf("  BAR0 raw 0x000..0x13f:\n");
    for (uint32_t off = 0; off < 0x140; off += 16) {
        printf("    %03x: %08x %08x %08x %08x\n",
               off,
               saa7164_readl(dev, off),
               saa7164_readl(dev, off + 4),
               saa7164_readl(dev, off + 8),
               saa7164_readl(dev, off + 12));
    }
}

void saa7164_dump_descriptors(const uint8_t *buf, size_t len) {
    size_t pos = 0;
    printf("SAA7164 Descriptors (%zu bytes):\n", len);
    while (pos + 4 <= len) {
        uint8_t dlen = buf[pos];
        uint8_t dtype = buf[pos + 1];
        uint8_t subtype = buf[pos + 2];
        uint8_t unitid = buf[pos + 3];
        if (dlen < 4 || pos + dlen > len) break;

        const char *tag = "OTHER";
        if (dtype == SAA_CS_INTERFACE) {
            switch (subtype) {
            case SAA_DESC_TUNER_UNIT:     tag = "TUNER_UNIT"; break;
            case SAA_DESC_EXTENSION_UNIT: tag = "EXTENSION_UNIT"; break;
            case SAA_DESC_HW_DESCR:       tag = "HW_DESCR"; break;
            case SAA_DESC_DRM_CAS_UNIT:   tag = "DRM_CAS_UNIT (0xF4)"; break;
            default: break;
            }
        }
        printf("  off=%4zu len=%2u type=0x%02x subtype=0x%02x unit=%2u  [%s]\n",
               pos, dlen, dtype, subtype, unitid, tag);
        pos += dlen;
    }
}
