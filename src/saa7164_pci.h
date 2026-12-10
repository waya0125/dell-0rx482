#ifndef RX482_SAA7164_PCI_H
#define RX482_SAA7164_PCI_H

#include <stddef.h>
#include <stdint.h>

/* PCI IDs for DELL 0RX482 (I-O DATA GV-DTV030 / GV-MVP/HS OEM) */
#define SAA7164_PCI_VENDOR_NXP      0x1131
#define SAA7164_PCI_DEVICE_7164     0x7164
#define SAA7164_SUBSYS_VENDOR_IO    0x10FC
#define SAA7164_SUBSYS_DEV_D052     0xD052 /* DELL 0RX482 (GV-DTV030) */
#define SAA7164_SUBSYS_DEV_D048     0xD048 /* I-O DATA GV-MVP/HS系 */

/* BAR0 MMIO register offsets (from Linux drivers/media/pci/saa7164/saa7164-reg.h) */
#define SAA_REG_DEVICE_VERSION          0x0030
#define SAA_REG_DOWNLOAD_FLAGS          0x0034
#define SAA_REG_DOWNLOAD_FLAG_ACK       0x0038
#define SAA_REG_DATAREADY_FLAG          0x003C
#define SAA_REG_DATAREADY_FLAG_ACK      0x0040
#define SAA_REG_BOOTLOADERERROR_FLAGS   0x0044
#define SAA_REG_2ND_VERSION             0x0050
#define SAA_REG_2ND_DOWNLOADFLAG_OFFSET 0x0054
#define SAA_REG_SECONDSTAGEERROR_FLAGS  0x0064
#define SAA_REG_DEADLOCK_DETECTED       0x006C
#define SAA_REG_SYSINIT_STATUS          0x0070
#define SAA_REG_SYSINIT_MODE            0x0074
#define SAA_REG_SYSINIT_SPEC            0x0078
#define SAA_REG_SYSINIT_INST            0x007C
#define SAA_REG_SYSINIT_CPULOAD         0x0080
#define SAA_REG_SYSINIT_REMAINHEAP      0x0084

/* SAA7164 ComRes commands & selectors */
#define SAA_CMD_SET_CUR                 0x01
#define SAA_CMD_GET_CUR                 0x81
#define SAA_CMD_GET_LEN                 0x85

#define SAA_SEL_GET_DESCRIPTORS         0x01
#define SAA_SEL_GET_FW_STATUS           0x08
#define SAA_SEL_GET_FW_VERSION          0x09

#define SAA_FLAG_CMD_INTERRUPT          0x02
#define SAA_FLAG_RESP_ERROR             0x01

/* Descriptor subtypes (USB/UVC-derived SAA7164 descriptor format) */
#define SAA_CS_INTERFACE                0x24
#define SAA_DESC_TUNER_UNIT             0x09
#define SAA_DESC_EXTENSION_UNIT         0x0B
#define SAA_DESC_HW_DESCR               0xF1
#define SAA_DESC_DRM_CAS_UNIT           0xF4

#pragma pack(push, 1)
struct saa7164_comres_hdr {
    uint8_t  id;
    uint8_t  flags;
    uint16_t size;
    uint32_t command;
    uint16_t controlselector;
    uint8_t  seqno;
};

struct saa7164_fw_status {
    uint32_t status;
    uint32_t mode;
    uint32_t devicespec;
    uint32_t deviceinst;
    uint32_t cpuload;
    uint32_t remainheap;
    uint32_t cpuclock;
    uint32_t ramspeed;
};
#pragma pack(pop)

/* Abstract transport ops so unit tests & mock mode work without physical PCIe hardware */
struct saa7164_ops {
    void *ctx;
    int (*i2c_write)(void *ctx, uint8_t addr7_or_8, const uint8_t *buf, size_t len);
    int (*i2c_read)(void *ctx, uint8_t addr7_or_8, const uint8_t *reg, size_t reg_len,
                    uint8_t *out, size_t out_len);
    int (*gpio_set)(void *ctx, uint32_t pin, uint32_t value);
    void (*sleep_ms)(void *ctx, uint32_t ms);
};

struct saa7164_pci_dev {
    char     bdf[32];
    uint16_t vendor;
    uint16_t device;
    uint16_t subsys_vendor;
    uint16_t subsys_device;
    int      bar0_fd;
    volatile uint8_t *bar0;
    size_t   bar0_size;
};

/* Scan /sys/bus/pci/devices for SAA7164 cards */
int saa7164_pci_scan(struct saa7164_pci_dev *out, size_t max_devs);

/* Open/close BAR0 MMIO via /sys/bus/pci/devices/<bdf>/resource0 */
int  saa7164_pci_open(struct saa7164_pci_dev *dev, const char *bdf);
void saa7164_pci_close(struct saa7164_pci_dev *dev);

/* Read 32-bit MMIO register from BAR0 */
uint32_t saa7164_readl(const struct saa7164_pci_dev *dev, uint32_t offset);

/* Print BAR0 bootloader / sysinit status registers */
void saa7164_dump_bar0_status(const struct saa7164_pci_dev *dev);

/* Send a ComRes command over the PCIe BAR0 ring buffer and wait for response */
int saa7164_pci_cmd(struct saa7164_pci_dev *dev,
                    uint8_t unit_id, uint32_t command, uint16_t selector,
                    uint8_t *buf, uint16_t len);

/* PCIe ComRes I2C & GPIO helpers (matching saa7164_api_i2c_* / modify_gpio) */
int saa7164_pci_i2c_write(struct saa7164_pci_dev *dev, uint8_t unit_id,
                          uint8_t reg, const uint8_t *data, size_t len);
int saa7164_pci_i2c_read(struct saa7164_pci_dev *dev, uint8_t unit_id,
                         uint8_t reg, uint8_t *out, size_t len);
int saa7164_pci_i2c_read_ex(struct saa7164_pci_dev *dev, uint8_t unit_id,
                            const uint8_t *reg, size_t reg_len,
                            uint8_t *out, size_t len);
int saa7164_pci_gpio_set(struct saa7164_pci_dev *dev, uint8_t unit_id,
                         uint32_t pin, uint8_t value);

/* Parse SAA7164 descriptor blob (from unit 0, GET_DESCRIPTORS) */
void saa7164_dump_descriptors(const uint8_t *buf, size_t len);

#endif /* RX482_SAA7164_PCI_H */
