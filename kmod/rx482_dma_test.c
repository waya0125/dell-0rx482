// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal diagnostic kernel module to test DELL 0RX482 (SAA7164 1131:7164,
 * subsys 10fc:d052) unit 8 TS DMA hwcfg + StateControl RUN(3) under IOMMU.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>

#define RX482_NUM_BUFS       8
#define RX482_PT_PAGES       16
#define RX482_BUF_ALLOC_SZ   (RX482_PT_PAGES * 4096)
#define RX482_PT_ALLOC_SZ    4096
#define RX482_PITCH          188
#define RX482_LINES          312
#define RX482_BUFSIZE        (RX482_PITCH * RX482_LINES)
#define RX482_CAP_BUFS       32
#define RX482_CAP_MAX        (RX482_CAP_BUFS * RX482_BUFSIZE)

#define RX482_HWCFG_BASE     0x2002c0
#define RX482_INT_STATUS     0x183f80
#define RX482_INT_ACK        0x183f90
#define SAA_CMD_SET_CUR      0x01
#define SAA_CMD_GET_CUR      0x81
#define SAA_CMD_GET_LEN      0x85
#define SAA_FLAG_CMD_INT     0x02
#define SAA_FLAG_CONT        0x10
#define SAA_FLAG_RESP_ERR    0x01

struct __packed saa_comres_hdr {
	u8  id;
	u8  flags;
	u16 size;
	u32 command;
	u16 controlselector;
	u8  seqno;
};

struct rx482_dev {
	struct pci_dev *pdev;
	void __iomem *bar0;
	u8 seq;
	void *buf_cpu[RX482_NUM_BUFS];
	dma_addr_t buf_dma[RX482_NUM_BUFS];
	__le64 *pt_cpu[RX482_NUM_BUFS];
	dma_addr_t pt_dma[RX482_NUM_BUFS];
	u8 *cap_buf;
	size_t cap_len;
	struct miscdevice mdev;
	bool mdev_reg;
};

static struct rx482_dev *g_rdev;

static ssize_t rx482_ts_read(struct file *filp, char __user *ubuf,
			     size_t count, loff_t *ppos)
{
	if (!g_rdev || !g_rdev->cap_buf)
		return 0;
	return simple_read_from_buffer(ubuf, count, ppos,
				       g_rdev->cap_buf, g_rdev->cap_len);
}

static const struct file_operations rx482_ts_fops = {
	.owner = THIS_MODULE,
	.read = rx482_ts_read,
	.llseek = default_llseek,
};

static void ring_write(void __iomem *ring, u32 ring_sz, u32 *wp,
		       const u8 *src, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		iowrite8(src[i], ring + *wp);
		*wp = (*wp + 1) % ring_sz;
	}
}

static void ring_read(void __iomem *ring, u32 ring_sz, u32 *rp,
		      u8 *dst, size_t n)
{
	size_t i;

	for (i = 0; i < n; i++) {
		dst[i] = ioread8(ring + *rp);
		*rp = (*rp + 1) % ring_sz;
	}
}

static int saa_cmd(struct rx482_dev *rdev, u8 unit_id, u32 command,
		   u16 selector, u8 *buf, u16 len, u8 err_out[4])
{
	u8 bar_loc = ioread8(rdev->bar0 + 0x22 + 9);
	u32 cmd_ring_off = readl(rdev->bar0 + bar_loc + 0);
	u32 resp_ring_off = readl(rdev->bar0 + bar_loc + 8);
	u32 swp_off = (u32)bar_loc + 16;
	u32 gwp_off = (u32)bar_loc + 24;
	u32 grp_off = (u32)bar_loc + 28;
	const u32 ring_sz = 0x1000;
	u16 sent = 0, recvd = 0;
	u8 my_seq;

	if (err_out)
		memset(err_out, 0, 4);

	writel(readl(rdev->bar0 + gwp_off), rdev->bar0 + grp_off);

	my_seq = rdev->seq++;
	if (rdev->seq == 0)
		rdev->seq = 1;

	do {
		struct saa_comres_hdr hdr;
		u16 rem = len - sent;
		u16 chunk = (rem > 256) ? 256 : rem;
		u32 swp = readl(rdev->bar0 + swp_off);

		hdr.id = unit_id;
		hdr.flags = SAA_FLAG_CMD_INT | ((rem > 256) ? SAA_FLAG_CONT : 0);
		hdr.size = chunk;
		hdr.command = command;
		hdr.controlselector = selector;
		hdr.seqno = my_seq;

		ring_write(rdev->bar0 + cmd_ring_off, ring_sz, &swp,
			   (const u8 *)&hdr, sizeof(hdr));
		if (chunk > 0) {
			if (buf) {
				ring_write(rdev->bar0 + cmd_ring_off, ring_sz,
					   &swp, buf + sent, chunk);
			} else {
				u8 zeros[256];

				memset(zeros, 0, chunk);
				ring_write(rdev->bar0 + cmd_ring_off, ring_sz,
					   &swp, zeros, chunk);
			}
		}
		wmb();
		writel(swp, rdev->bar0 + swp_off);
		sent += chunk;
	} while (sent < len);

	for (;;) {
		int t, got_chunk = 0;

		for (t = 0; t < 200; t++) {
			u32 gwp = readl(rdev->bar0 + gwp_off);
			u32 grp = readl(rdev->bar0 + grp_off);
			u32 avail = (gwp >= grp) ? (gwp - grp) : (ring_sz - grp + gwp);

			if (avail >= sizeof(struct saa_comres_hdr)) {
				struct saa_comres_hdr rhdr;
				u16 k;
				int w;

				ring_read(rdev->bar0 + resp_ring_off, ring_sz,
					  &grp, (u8 *)&rhdr, sizeof(rhdr));
				for (w = 0; w < 50 && rhdr.size > 0; w++) {
					u32 rem_avail;

					gwp = readl(rdev->bar0 + gwp_off);
					rem_avail = (gwp >= grp) ? (gwp - grp)
								 : (ring_sz - grp + gwp);
					if (rem_avail >= rhdr.size)
						break;
					usleep_range(1000, 1500);
				}
				for (k = 0; k < rhdr.size; k++) {
					u8 b = 0;

					ring_read(rdev->bar0 + resp_ring_off,
						  ring_sz, &grp, &b, 1);
					if (err_out && k < 4)
						err_out[k] = b;
					if (buf && recvd < len)
						buf[recvd] = b;
					recvd++;
				}
				wmb();
				writel(grp, rdev->bar0 + grp_off);
				if (rhdr.flags & SAA_FLAG_RESP_ERR) {
					dev_info(&rdev->pdev->dev,
						 "rx482_dma: cmd err unit=%u sel=0x%x flags=0x%02x size=%u err=%02x%02x%02x%02x\n",
						 unit_id, selector, rhdr.flags, rhdr.size,
						 err_out ? err_out[0] : 0,
						 err_out ? err_out[1] : 0,
						 err_out ? err_out[2] : 0,
						 err_out ? err_out[3] : 0);
					return -EIO;
				}
				got_chunk = 1;
				if (!(rhdr.flags & SAA_FLAG_CONT))
					return recvd;
				break;
			}
			msleep(5);
		}
		if (!got_chunk)
			return -ETIMEDOUT;
	}
}

static void dump_fw_debug(struct rx482_dev *rdev)
{
	u8 *dbg = kzalloc(260, GFP_KERNEL);
	int i;

	if (!dbg)
		return;
	for (i = 0; i < 32; i++) {
		u32 res = 0;
		int r;

		memset(dbg, 0, 260);
		r = saa_cmd(rdev, 0, SAA_CMD_GET_CUR, 0x0c, dbg, 260, NULL);
		if (r < 4)
			break;
		memcpy(&res, dbg, 4);
		if (res != 0)
			break;
		dbg[259] = '\0';
		dev_info(&rdev->pdev->dev, "rx482_dma [fw-dbg]: %s\n",
			 (const char *)(dbg + 4));
	}
	kfree(dbg);
}

static int saa_i2c_read1(struct rx482_dev *rdev, u8 unit_id, u8 reg, u8 *val_out)
{
	u8 len_buf[2] = { 0, 0 };
	u8 *buf;
	u16 sz = 256;
	u32 rlen = 1, dlen = 1;
	int r;

	if (saa_cmd(rdev, unit_id, SAA_CMD_GET_LEN, 0x00, len_buf, 2, NULL) >= 0) {
		u16 got_sz = (u16)(len_buf[0] | ((u16)len_buf[1] << 8));
		if (got_sz > 0 && got_sz <= 256)
			sz = got_sz;
	}
	buf = kzalloc(256, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	memcpy(buf + 0, &rlen, 4);
	memcpy(buf + 4, &dlen, 4);
	buf[8] = reg;
	r = saa_cmd(rdev, unit_id, SAA_CMD_GET_CUR, 0x00, buf, sz, NULL);
	if (r >= 10)
		*val_out = buf[9];
	kfree(buf);
	return (r >= 10) ? 0 : -EIO;
}

static void init_internal_bcas(struct rx482_dev *rdev)
{
	u8 err[4], *info, *ev, *req;
	u32 status = 0, seq = 0;
	int r, d, tries;

	r = saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x1f, (u8 *)&status, sizeof(status), err);
	dev_info(&rdev->pdev->dev, "rx482_dma: unit 18 GetCardStatus -> %d status=%u\n",
		 r, status);
	if (r < 0 || status == 0)
		return;

	info = kzalloc(262, GFP_KERNEL);
	ev = kzalloc(540, GFP_KERNEL);
	req = kzalloc(272, GFP_KERNEL);
	if (!info || !ev || !req)
		goto out_free;

	info[8] = 1;
	info[16] = 8;
	info[17] = 1;
	info[24] = 1;
	r = saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x1e, info, 262, err);
	dev_info(&rdev->pdev->dev, "rx482_dma: unit 18 GetCardInfo 262B -> %d\n", r);

	for (d = 0; d < 4; d++) {
		u32 ev_code;

		memset(ev, 0, 540);
		r = saa_cmd(rdev, 18, SAA_CMD_GET_CUR, 0x20, ev, 540, err);
		if (r < 8)
			break;
		memcpy(&ev_code, ev + 4, 4);
		if (le32_to_cpu((__le32)ev_code) != 0)
			break;
		seq++;
		{
			u8 comp[12];
			__le32 seq_le = cpu_to_le32(seq);

			memset(comp, 0, sizeof(comp));
			memcpy(comp + 4, &seq_le, 4);
			(void)saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x21, comp, sizeof(comp), err);
		}
	}

	{
		__le32 hdr_le = cpu_to_le32(0x30);

		memcpy(req + 4, &hdr_le, 4);
		req[8] = 0x30;
		r = saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x22, req, 272, err);
		dev_info(&rdev->pdev->dev,
			 "rx482_dma: unit 18 CardAccessSetRequest(0x30) -> %d\n", r);
		if (r < 0)
			goto out_free;
	}

	msleep(60);
	for (tries = 0; tries < 20; tries++) {
		u32 ev_code;

		memset(ev, 0, 540);
		r = saa_cmd(rdev, 18, SAA_CMD_GET_CUR, 0x20, ev, 540, err);
		if (r >= 8) {
			memcpy(&ev_code, ev + 4, 4);
			if (le32_to_cpu((__le32)ev_code) == 0) {
				u8 comp[12];
				__le32 seq_le;

				seq++;
				seq_le = cpu_to_le32(seq);
				memset(comp, 0, sizeof(comp));
				memcpy(comp + 4, &seq_le, 4);
				(void)saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x21,
					      comp, sizeof(comp), err);
				(void)saa_cmd(rdev, 18, SAA_CMD_GET_CUR, 0x20,
					      ev, 540, err);
				dev_info(&rdev->pdev->dev,
					 "rx482_dma: B-CAS event completed (try=%d seq=%u)\n",
					 tries, seq);
				break;
			}
		}
		msleep(30);
	}
	dump_fw_debug(rdev);

out_free:
	kfree(req);
	kfree(ev);
	kfree(info);
}

static void program_hwcfg(struct rx482_dev *rdev)
{
	int i;

	writel(0, rdev->bar0 + RX482_HWCFG_BASE + 0x00); /* bufcounter */
	writel(RX482_PITCH, rdev->bar0 + RX482_HWCFG_BASE + 0x08); /* pitch */
	writel(RX482_BUFSIZE, rdev->bar0 + RX482_HWCFG_BASE + 0x0c); /* bufsize */
	for (i = 0; i < RX482_NUM_BUFS; i++) {
		writel(0, rdev->bar0 + RX482_HWCFG_BASE + 0x10 + i * 4);
		writel(lower_32_bits(rdev->pt_dma[i]),
		       rdev->bar0 + RX482_HWCFG_BASE + 0x30 + i * 8);
		writel(upper_32_bits(rdev->pt_dma[i]),
		       rdev->bar0 + RX482_HWCFG_BASE + 0x34 + i * 8);
	}
	wmb();
	dev_info(&rdev->pdev->dev,
		 "rx482_dma: programmed hwcfg bufcounter=%u pitch=%u bufsize=%u pt0=%pad\n",
		 readl(rdev->bar0 + RX482_HWCFG_BASE + 0x00),
		 readl(rdev->bar0 + RX482_HWCFG_BASE + 0x08),
		 readl(rdev->bar0 + RX482_HWCFG_BASE + 0x0c),
		 &rdev->pt_dma[0]);
}

static int rx482_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct rx482_dev *rdev;
	u8 err[4], s;
	int i, j, ret;

	ret = pci_enable_device(pdev);
	if (ret)
		return ret;
	pci_set_master(pdev);

	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		goto err_disable;

	rdev = kzalloc(sizeof(*rdev), GFP_KERNEL);
	if (!rdev) {
		ret = -ENOMEM;
		goto err_disable;
	}
	rdev->pdev = pdev;
	rdev->seq = 1;
	pci_set_drvdata(pdev, rdev);

	rdev->bar0 = pci_iomap(pdev, 0, 0);
	if (!rdev->bar0) {
		ret = -ENOMEM;
		goto err_free_dev;
	}

	rdev->cap_buf = vmalloc(RX482_CAP_MAX);
	if (!rdev->cap_buf) {
		ret = -ENOMEM;
		goto err_unmap;
	}
	rdev->cap_len = 0;

	for (i = 0; i < RX482_NUM_BUFS; i++) {
		rdev->buf_cpu[i] = dma_alloc_coherent(&pdev->dev, RX482_BUF_ALLOC_SZ,
						      &rdev->buf_dma[i], GFP_KERNEL);
		rdev->pt_cpu[i] = dma_alloc_coherent(&pdev->dev, RX482_PT_ALLOC_SZ,
						     &rdev->pt_dma[i], GFP_KERNEL);
		if (!rdev->buf_cpu[i] || !rdev->pt_cpu[i]) {
			ret = -ENOMEM;
			goto err_free_dma;
		}
		memset(rdev->buf_cpu[i], 0xAA, RX482_BUF_ALLOC_SZ);
		memset(rdev->pt_cpu[i], 0, RX482_PT_ALLOC_SZ);
		for (j = 0; j < RX482_PT_PAGES; j++)
			rdev->pt_cpu[i][j] = cpu_to_le64((u64)rdev->buf_dma[i] + (u64)j * 4096ULL);
	}

	{
		u8 r80 = 0xff, rb0 = 0xff;
		u8 probe[4] = { 0x00, 0x00, 0x01, 0x01 };

		(void)saa_i2c_read1(rdev, 5, 0x80, &r80);
		(void)saa_i2c_read1(rdev, 5, 0xb0, &rb0);
		dev_info(&pdev->dev, "rx482_dma: demod lock check r80=0x%02x rb0=0x%02x\n",
			 r80, rb0);

		dump_fw_debug(rdev);

		ret = saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x01, probe, sizeof(probe), err);
		dev_info(&pdev->dev, "rx482_dma: unit 8 PROBE_CONTROL(0x01) -> %d\n", ret);
		dump_fw_debug(rdev);

		ret = saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x02, probe, sizeof(probe), err);
		dev_info(&pdev->dev, "rx482_dma: unit 8 COMMIT_CONTROL(0x02) -> %d\n", ret);
		dump_fw_debug(rdev);
	}
	{
		static const u32 pids[4] = { 0x0100, 0x0110, 0x01f0, 0x0901 };
		int p;

		init_internal_bcas(rdev);
		for (p = 0; p < 4; p++) {
			__le32 pid_le = cpu_to_le32(pids[p]);

			ret = saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x00,
				      (u8 *)&pid_le, sizeof(pid_le), err);
			dev_info(&pdev->dev,
				 "rx482_dma: unit 18 ISDBTSetPID(0x%04x) -> %d\n",
				 pids[p], ret);
			dump_fw_debug(rdev);
		}
	}
	program_hwcfg(rdev);

	s = 1;
	ret = saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	dev_info(&pdev->dev, "rx482_dma: unit 8 ACQUIRE(1) -> %d\n", ret);
	dump_fw_debug(rdev);

	s = 2;
	ret = saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	dev_info(&pdev->dev, "rx482_dma: unit 8 PAUSE(2) -> %d\n", ret);
	dump_fw_debug(rdev);

	s = 3;
	ret = saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	dev_info(&pdev->dev, "rx482_dma: unit 8 RUN(3) -> %d\n", ret);
	dump_fw_debug(rdev);

	if (ret >= 0) {
		u32 last_wp = 0, completed_bufs = 0, irq_acks = 0;
		int iter;

		for (iter = 0; iter < 400 && rdev->cap_len < RX482_CAP_MAX; iter++) {
			u32 is[4], wp;
			int k;

			for (k = 0; k < 4; k++) {
				is[k] = readl(rdev->bar0 + RX482_INT_STATUS + k * 4);
				if (is[k]) {
					if (irq_acks < 5) {
						dev_info(&pdev->dev,
							 "rx482_dma: int_status[%d]=0x%08x\n",
							 k, is[k]);
					}
					writel(is[k], rdev->bar0 + RX482_INT_ACK + k * 4);
					irq_acks++;
				}
			}

			wp = readl(rdev->bar0 + RX482_HWCFG_BASE + 0x00);
			while (wp < RX482_NUM_BUFS && last_wp != wp) {
				if (rdev->cap_len + RX482_BUFSIZE <= RX482_CAP_MAX) {
					memcpy(rdev->cap_buf + rdev->cap_len,
					       rdev->buf_cpu[last_wp],
					       RX482_BUFSIZE);
					rdev->cap_len += RX482_BUFSIZE;
				}
				last_wp = (last_wp + 1) % RX482_NUM_BUFS;
				completed_bufs++;
			}
			msleep(5);
		}
		dev_info(&pdev->dev,
			 "rx482_dma: capture done completed_bufs=%u cap_len=%zu final_wp=%u irq_acks=%u\n",
			 completed_bufs, rdev->cap_len,
			 readl(rdev->bar0 + RX482_HWCFG_BASE + 0x00), irq_acks);
	}

	s = 2;
	(void)saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	s = 1;
	(void)saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	s = 0;
	(void)saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
	{
		static const u32 pids[4] = { 0x0100, 0x0110, 0x01f0, 0x0901 };
		int p;

		for (p = 0; p < 4; p++) {
			__le32 pid_le = cpu_to_le32(pids[p]);
			(void)saa_cmd(rdev, 18, SAA_CMD_SET_CUR, 0x01,
				      (u8 *)&pid_le, sizeof(pid_le), err);
		}
	}
	dump_fw_debug(rdev);

	g_rdev = rdev;
	rdev->mdev.minor = MISC_DYNAMIC_MINOR;
	rdev->mdev.name = "rx482_ts0";
	rdev->mdev.fops = &rx482_ts_fops;
	if (misc_register(&rdev->mdev) == 0) {
		rdev->mdev_reg = true;
		dev_info(&pdev->dev, "rx482_dma: registered /dev/rx482_ts0 (%zu bytes)\n",
			 rdev->cap_len);
	}
	return 0;

err_free_dma:
	for (i = 0; i < RX482_NUM_BUFS; i++) {
		if (rdev->pt_cpu[i])
			dma_free_coherent(&pdev->dev, RX482_PT_ALLOC_SZ,
					  rdev->pt_cpu[i], rdev->pt_dma[i]);
		if (rdev->buf_cpu[i])
			dma_free_coherent(&pdev->dev, RX482_BUF_ALLOC_SZ,
					  rdev->buf_cpu[i], rdev->buf_dma[i]);
	}
	vfree(rdev->cap_buf);
err_unmap:
	pci_iounmap(pdev, rdev->bar0);
err_free_dev:
	kfree(rdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void rx482_remove(struct pci_dev *pdev)
{
	struct rx482_dev *rdev = pci_get_drvdata(pdev);
	u8 err[4], s = 0;
	int i;

	if (rdev) {
		if (rdev->mdev_reg) {
			misc_deregister(&rdev->mdev);
			rdev->mdev_reg = false;
		}
		g_rdev = NULL;
		(void)saa_cmd(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1, err);
		for (i = 0; i < RX482_NUM_BUFS; i++) {
			if (rdev->pt_cpu[i])
				dma_free_coherent(&pdev->dev, RX482_PT_ALLOC_SZ,
						  rdev->pt_cpu[i], rdev->pt_dma[i]);
			if (rdev->buf_cpu[i])
				dma_free_coherent(&pdev->dev, RX482_BUF_ALLOC_SZ,
						  rdev->buf_cpu[i], rdev->buf_dma[i]);
		}
		vfree(rdev->cap_buf);
		if (rdev->bar0)
			pci_iounmap(pdev, rdev->bar0);
		kfree(rdev);
	}
	pci_disable_device(pdev);
}

static const struct pci_device_id rx482_ids[] = {
	{ PCI_DEVICE_SUB(0x1131, 0x7164, 0x10fc, 0xd052) },
	{ }
};
MODULE_DEVICE_TABLE(pci, rx482_ids);

static struct pci_driver rx482_driver = {
	.name = "rx482_dma_test",
	.id_table = rx482_ids,
	.probe = rx482_probe,
	.remove = rx482_remove,
};
module_pci_driver(rx482_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DELL 0RX482 SAA7164 unit 8 DMA diagnostic module");
