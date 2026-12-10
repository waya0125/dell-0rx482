#define _POSIX_C_SOURCE 200809L
#include "rx482_ioctl.h"
#include "saa7164_pci.h"
#include "tco_demod.h"
#include "tda18271_isdbt.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static int ioc_comres(int fd, uint8_t unit_id, uint32_t command, uint16_t selector,
                      uint8_t *buf, uint16_t len) {
    struct rx482_comres_req req;
    memset(&req, 0, sizeof(req));
    req.unit_id  = unit_id;
    req.selector = selector;
    req.command  = command;
    req.len      = len;
    if (len > sizeof(req.data)) return -1;
    if (buf && len > 0) memcpy(req.data, buf, len);
    if (ioctl(fd, RX482_IOC_COMRES, &req) < 0) return -1;
    if (buf && len > 0) {
        uint16_t copy_len = req.out_len < len ? req.out_len : len;
        memcpy(buf, req.data, copy_len);
    }
    return (int)req.out_len;
}

static int fd_i2c_write(void *ctx, uint8_t addr, const uint8_t *buf, size_t len) {
    int fd = *(int *)ctx;
    if (len < 1 || len > 230) return -1;

    uint8_t len_buf[2] = { 0, 0 };
    if (ioc_comres(fd, 5, SAA_CMD_GET_LEN, 0x00, len_buf, sizeof(len_buf)) < 0) return -1;
    uint16_t sz = (uint16_t)(len_buf[0] | ((uint16_t)len_buf[1] << 8));
    if (sz == 0 || sz > 256) sz = 256;

    uint8_t pkt[256];
    memset(pkt, 0, sizeof(pkt));
    uint32_t rlen = 1;
    uint32_t dlen;
    if (addr == TDA18271_DEFAULT_I2C_ADDR) {
        dlen = (uint32_t)(len + 1);
        memcpy(pkt + 0, &rlen, 4);
        memcpy(pkt + 4, &dlen, 4);
        pkt[8] = 0xFE;
        pkt[9] = addr;
        memcpy(pkt + 10, buf, len);
    } else {
        dlen = (uint32_t)(len - 1);
        memcpy(pkt + 0, &rlen, 4);
        memcpy(pkt + 4, &dlen, 4);
        pkt[8] = buf[0];
        if (len > 1) memcpy(pkt + 9, buf + 1, len - 1);
    }
    return (ioc_comres(fd, 5, SAA_CMD_SET_CUR, 0x00, pkt, sz) >= 0) ? 0 : -1;
}

static int fd_i2c_read(void *ctx, uint8_t addr, const uint8_t *reg, size_t reg_len,
                       uint8_t *out, size_t out_len) {
    int fd = *(int *)ctx;
    if (!out || out_len > 220) return -1;

    uint8_t len_buf[2] = { 0, 0 };
    if (ioc_comres(fd, 5, SAA_CMD_GET_LEN, 0x00, len_buf, sizeof(len_buf)) < 0) return -1;
    uint16_t sz = (uint16_t)(len_buf[0] | ((uint16_t)len_buf[1] << 8));
    if (sz == 0 || sz > 256) sz = 256;

    uint8_t pkt[256];
    memset(pkt, 0, sizeof(pkt));
    uint32_t rlen;
    uint32_t dlen = (uint32_t)out_len;
    if (addr == TDA18271_DEFAULT_I2C_ADDR) {
        if (reg_len > 14) return -1;
        rlen = (uint32_t)(2 + reg_len);
        memcpy(pkt + 0, &rlen, 4);
        memcpy(pkt + 4, &dlen, 4);
        pkt[8] = 0xFE;
        pkt[9] = (uint8_t)(addr | 0x01u);
        if (reg_len > 0 && reg) memcpy(pkt + 10, reg, reg_len);
    } else {
        if (reg_len < 1 || reg_len > 16) return -1;
        rlen = (uint32_t)reg_len;
        memcpy(pkt + 0, &rlen, 4);
        memcpy(pkt + 4, &dlen, 4);
        memcpy(pkt + 8, reg, reg_len);
    }

    int got = ioc_comres(fd, 5, SAA_CMD_GET_CUR, 0x00, pkt, sz);
    if (got < (int)(8 + rlen + out_len)) return -1;
    memcpy(out, pkt + 8 + rlen, out_len);
    return 0;
}

static int fd_gpio_set(void *ctx, uint32_t pin, uint32_t value) {
    int fd = *(int *)ctx;
    uint8_t buf[5];
    memcpy(buf, &pin, 4);
    buf[4] = (uint8_t)value;
    if (ioc_comres(fd, 5, SAA_CMD_SET_CUR, 0x01, buf, sizeof(buf)) >= 0) return 0;
    return (ioc_comres(fd, 3, SAA_CMD_SET_CUR, 0x01, buf, sizeof(buf)) >= 0) ? 0 : -1;
}

static void fd_sleep_ms(void *ctx, uint32_t ms) {
    (void)ctx;
    struct timespec ts = { ms / 1000u, (long)(ms % 1000u) * 1000000L };
    nanosleep(&ts, NULL);
}

/* ---- Dynamic PAT/PMT -> unit 18 ISDBTSetPID auto-registration ---- */
struct sec_buf {
    uint8_t  data[1024];
    size_t   len;
    uint16_t expected;
    bool     active;
};

struct pid_tracker {
    int            fd;
    uint8_t        is_pmt[8192];
    uint8_t        added[8192];
    struct sec_buf sec[8192];
};

static void register_pid(struct pid_tracker *pt, uint16_t pid) {
    if (pid >= 8192 || pid == 0x1fff || pt->added[pid]) return;
    pt->added[pid] = 1;
    uint8_t le[4] = {
        (uint8_t)(pid & 0xffu),
        (uint8_t)((pid >> 8) & 0x1fu),
        0, 0
    };
    int r = ioc_comres(pt->fd, 18, SAA_CMD_SET_CUR, 0x00, le, sizeof(le));
    (void)r;
}

static void clear_all_pids(struct pid_tracker *pt) {
    for (uint16_t pid = 0; pid < 8192; pid++) {
        if (!pt->added[pid]) continue;
        uint8_t le[4] = {
            (uint8_t)(pid & 0xffu),
            (uint8_t)((pid >> 8) & 0x1fu),
            0, 0
        };
        (void)ioc_comres(pt->fd, 18, SAA_CMD_SET_CUR, 0x01, le, sizeof(le));
        pt->added[pid] = 0;
    }
}

static void handle_section(struct pid_tracker *pt, uint16_t pid, const uint8_t *sec, size_t total) {
    if (total < 3) return;
    uint8_t table_id = sec[0];

    if (pid == 0x0000 && table_id == 0x00 && total >= 12) {
        size_t pos = 8;
        size_t end = total - 4;
        while (pos + 4 <= end) {
            uint16_t prog = (uint16_t)((sec[pos] << 8) | sec[pos + 1]);
            uint16_t pmt_pid = (uint16_t)(((sec[pos + 2] & 0x1fu) << 8) | sec[pos + 3]);
            if (prog != 0 && pmt_pid < 8192) {
                pt->is_pmt[pmt_pid] = 1;
            }
            pos += 4;
        }
    } else if (pt->is_pmt[pid] && table_id == 0x02 && total >= 16) {
        uint16_t prog_info_len = (uint16_t)(((sec[10] & 0x0fu) << 8) | sec[11]);
        size_t pos = 12;
        size_t end = total - 4;
        if (pos + prog_info_len <= end) {
            pos += prog_info_len;
        }
        while (pos + 5 <= end) {
            uint8_t stype = sec[pos];
            uint16_t es_pid = (uint16_t)(((sec[pos + 1] & 0x1fu) << 8) | sec[pos + 2]);
            uint16_t es_info_len = (uint16_t)(((sec[pos + 3] & 0x0fu) << 8) | sec[pos + 4]);
            /* Only register full-seg video (0x02) & audio (0x0f) in unit 18 slots (skip 1-seg/SI/DSM-CC) */
            if (stype == 0x02 || stype == 0x0f) {
                register_pid(pt, es_pid);
            }
            pos += 5;
            if (pos + es_info_len <= end) {
                pos += es_info_len;
            } else {
                break;
            }
        }
    }
}

static void inspect_ts_packet(struct pid_tracker *pt, const uint8_t *pkt) {
    if (pkt[0] != 0x47) return;
    uint16_t pid = (uint16_t)(((pkt[1] & 0x1fu) << 8) | pkt[2]);
    if (pid != 0x0000 && !pt->is_pmt[pid]) return;

    uint8_t afc = (pkt[3] >> 4) & 0x03u;
    size_t off = 4;
    if (afc == 2 || afc == 0) return;
    if (afc == 3) {
        if (off >= 188) return;
        off += 1u + pkt[off];
    }
    if (off >= 188) return;

    struct sec_buf *sb = &pt->sec[pid];
    if (pkt[1] & 0x40u) {
        uint8_t pointer = pkt[off++];
        off += pointer;
        if (off + 3 > 188) { sb->active = false; return; }
        uint16_t sec_len = (uint16_t)(((pkt[off + 1] & 0x0fu) << 8) | pkt[off + 2]);
        size_t expected = 3u + sec_len;
        if (expected > sizeof(sb->data)) { sb->active = false; return; }
        sb->expected = (uint16_t)expected;
        sb->len = 0;
        sb->active = true;
    }
    if (!sb->active) return;

    size_t chunk = 188u - off;
    size_t need = (size_t)sb->expected - sb->len;
    if (chunk > need) chunk = need;
    memcpy(sb->data + sb->len, pkt + off, chunk);
    sb->len += chunk;
    if (sb->len >= sb->expected) {
        sb->active = false;
        handle_section(pt, pid, sb->data, sb->expected);
    }
}

static int write_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t w = write(fd, buf + sent, len - sent);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (size_t)w;
    }
    return 0;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s [--device /dev/rx482_ts0] [--stats] <ch> <sec|-> <out|->\n", prog);
}

int main(int argc, char **argv) {
    const char *dev_path = "/dev/rx482_ts0";
    bool stats = false;
    int argi = 1;
    while (argi < argc && argv[argi][0] == '-' && argv[argi][1] != '\0') {
        if (strcmp(argv[argi], "--device") == 0 && argi + 1 < argc) {
            dev_path = argv[++argi];
        } else if (strcmp(argv[argi], "--stats") == 0) {
            stats = true;
        } else {
            usage(argv[0]);
            return 1;
        }
        argi++;
    }
    if (argc - argi < 3) {
        usage(argv[0]);
        return 1;
    }

    int ch = atoi(argv[argi]);
    int seconds = (strcmp(argv[argi + 1], "-") == 0) ? 0 : atoi(argv[argi + 1]);
    const char *out_path = argv[argi + 2];

    uint32_t freq_hz = 0;
    if (isdbt_uhf_ch_to_freq_hz(ch, &freq_hz) != 0) {
        fprintf(stderr, "recrx482: invalid UHF channel %d\n", ch);
        return 1;
    }

    int fd = open(dev_path, O_RDWR);
    if (fd < 0) {
        perror("recrx482 open device");
        return 1;
    }

    int out_fd = STDOUT_FILENO;
    if (strcmp(out_path, "-") != 0) {
        out_fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) {
            perror("recrx482 open output");
            close(fd);
            return 1;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    struct saa7164_ops ops = {
        .ctx = &fd,
        .i2c_write = fd_i2c_write,
        .i2c_read  = fd_i2c_read,
        .gpio_set  = fd_gpio_set,
        .sleep_ms  = fd_sleep_ms,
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

    uint8_t tda_id = 0;
    bool locked = false;
    uint32_t strength = 0, raw_cn = 0;
    if (tco_demod_init(&demod) != 0 ||
        tda18271_probe(&tuner, &tda_id) != 0 ||
        tda18271_init(&tuner) != 0 ||
        tco_demod_enable_agc(&demod, true) != 0 ||
        tda18271_set_isdbt_freq(&tuner, freq_hz) != 0 ||
        tco_demod_acquire(&demod, &locked) != 0) {
        fprintf(stderr, "recrx482: tune failed on ch %d\n", ch);
        if (out_fd != STDOUT_FILENO) close(out_fd);
        close(fd);
        return 1;
    }
    (void)tco_demod_get_signal_strength(&demod, &strength, &raw_cn);
    fprintf(stderr, "recrx482: ch=%d locked=%d cn=%u dB (raw=0x%06x)\n",
            ch, locked ? 1 : 0, strength, raw_cn);

    struct pid_tracker *pt = calloc(1, sizeof(*pt));
    if (!pt) {
        perror("recrx482 calloc");
        if (out_fd != STDOUT_FILENO) close(out_fd);
        close(fd);
        return 1;
    }
    pt->fd = fd;

    if (ioctl(fd, RX482_IOC_START) < 0) {
        perror("RX482_IOC_START");
        if (out_fd != STDOUT_FILENO) close(out_fd);
        close(fd);
        return 1;
    }

    struct timespec t_start, t_now;
    clock_gettime(CLOCK_MONOTONIC, &t_start);

    uint8_t buf[65536];
    size_t carry = 0;
    uint64_t total_bytes = 0;

    while (!g_stop) {
        if (seconds > 0) {
            clock_gettime(CLOCK_MONOTONIC, &t_now);
            double elapsed = (double)(t_now.tv_sec - t_start.tv_sec) +
                             (double)(t_now.tv_nsec - t_start.tv_nsec) / 1e9;
            if (elapsed >= (double)seconds) break;
        }
        if (carry >= sizeof(buf)) carry = 0;
        ssize_t n = read(fd, buf + carry, sizeof(buf) - carry);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (n == 0) break;

        size_t total = carry + (size_t)n;
        size_t aligned = (total / 188u) * 188u;
        for (size_t off = 0; off < aligned; off += 188u) {
            inspect_ts_packet(pt, buf + off);
        }
        if (aligned > 0) {
            if (write_all(out_fd, buf, aligned) != 0) {
                g_stop = 1;
                break;
            }
            total_bytes += aligned;
        }
        carry = total - aligned;
        if (carry > 0) memmove(buf, buf + aligned, carry);
    }

    (void)ioctl(fd, RX482_IOC_STOP);
    clear_all_pids(pt);
    free(pt);
    if (stats) {
        fprintf(stderr, "recrx482: total_bytes=%llu pkts=%llu\n",
                (unsigned long long)total_bytes,
                (unsigned long long)(total_bytes / 188u));
    }
    if (out_fd != STDOUT_FILENO) close(out_fd);
    close(fd);
    return 0;
}
