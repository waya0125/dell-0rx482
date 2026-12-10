// SPDX-License-Identifier: GPL-2.0
/*
 * IRQ-driven streaming kernel module for DELL 0RX482 (SAA7164 1131:7164,
 * subsys 10fc:d052), exposing /dev/rx482_ts0 with ComRes ioctl + TS read().
 */
#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kfifo.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include "../src/rx482_ioctl.h"

#define RX482_NUM_BUFS       8
#define RX482_PT_PAGES       16
#define RX482_BUF_ALLOC_SZ   (RX482_PT_PAGES * 4096)
#define RX482_PT_ALLOC_SZ    4096
#define RX482_PITCH          188
#define RX482_LINES          312
#define RX482_BUFSIZE        (RX482_PITCH * RX482_LINES)
#define RX482_FIFO_SZ        (4 * 1024 * 1024)

#define RX482_HWCFG_BASE     0x2002c0
#define RX482_INT_STATUS     0x183f80
#define RX482_INT_ACK        0x183f90
#define RX482_TS_INT_BIT     0x00200000U /* intid 0x75 = reg3 bit21 */

#define SAA_CMD_SET_CUR      0x01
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

struct rx482_ts_dev {
	struct pci_dev *pdev;
	void __iomem *bar0;
	struct mutex cmd_lock;
	spinlock_t fifo_lock;
	wait_queue_head_t wq;
	DECLARE_KFIFO_PTR(fifo, u8);
	atomic_t opened;
	bool streaming;
	u32 last_wp;
	u64 irq_count;
	u64 drop_bytes;
	u8 seq;
	void *buf_cpu[RX482_NUM_BUFS];
	dma_addr_t buf_dma[RX482_NUM_BUFS];
	__le64 *pt_cpu[RX482_NUM_BUFS];
	dma_addr_t pt_dma[RX482_NUM_BUFS];
	struct miscdevice mdev;
	bool mdev_reg;
};

static struct rx482_ts_dev *g_ts_dev;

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

static int saa_cmd_locked(struct rx482_ts_dev *rdev, u8 unit_id, u32 command,
			  u16 selector, u8 *buf, u16 len)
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
					if (buf && recvd < len)
						buf[recvd] = b;
					recvd++;
				}
				wmb();
				writel(grp, rdev->bar0 + grp_off);
				if (rhdr.flags & SAA_FLAG_RESP_ERR)
					return -EIO;
				got_chunk = 1;
				if (!(rhdr.flags & SAA_FLAG_CONT))
					return recvd;
				break;
			}
			usleep_range(1000, 2000);
		}
		if (!got_chunk)
			return -ETIMEDOUT;
	}
}

static void program_hwcfg(struct rx482_ts_dev *rdev)
{
	int i;

	writel(0, rdev->bar0 + RX482_HWCFG_BASE + 0x00);
	writel(RX482_PITCH, rdev->bar0 + RX482_HWCFG_BASE + 0x08);
	writel(RX482_BUFSIZE, rdev->bar0 + RX482_HWCFG_BASE + 0x0c);
	for (i = 0; i < RX482_NUM_BUFS; i++) {
		writel(0, rdev->bar0 + RX482_HWCFG_BASE + 0x10 + i * 4);
		writel(lower_32_bits(rdev->pt_dma[i]),
		       rdev->bar0 + RX482_HWCFG_BASE + 0x30 + i * 8);
		writel(upper_32_bits(rdev->pt_dma[i]),
		       rdev->bar0 + RX482_HWCFG_BASE + 0x34 + i * 8);
	}
	wmb();
}

static irqreturn_t rx482_irq(int irq, void *dev_id)
{
	struct rx482_ts_dev *rdev = dev_id;
	u32 is[4];
	int k, handled = 0;

	for (k = 0; k < 4; k++) {
		is[k] = readl(rdev->bar0 + RX482_INT_STATUS + k * 4);
		if (is[k] == 0xFFFFFFFFU)
			return IRQ_NONE;
		if (is[k])
			handled = 1;
	}
	if (!handled)
		return IRQ_NONE;

	for (k = 0; k < 4; k++) {
		if (is[k])
			writel(is[k], rdev->bar0 + RX482_INT_ACK + k * 4);
	}

	if (READ_ONCE(rdev->streaming) && (is[3] & RX482_TS_INT_BIT)) {
		unsigned long flags;
		u32 wp = readl(rdev->bar0 + RX482_HWCFG_BASE + 0x00);
		bool woke = false;

		spin_lock_irqsave(&rdev->fifo_lock, flags);
		while (wp < RX482_NUM_BUFS && rdev->last_wp != wp) {
			u32 copied = kfifo_in(&rdev->fifo,
					      rdev->buf_cpu[rdev->last_wp],
					      RX482_BUFSIZE);
			if (copied < RX482_BUFSIZE)
				rdev->drop_bytes += (RX482_BUFSIZE - copied);
			rdev->last_wp = (rdev->last_wp + 1) % RX482_NUM_BUFS;
			woke = true;
		}
		rdev->irq_count++;
		spin_unlock_irqrestore(&rdev->fifo_lock, flags);
		if (woke)
			wake_up_interruptible(&rdev->wq);
	}

	return IRQ_HANDLED;
}

static int rx482_start_stream(struct rx482_ts_dev *rdev)
{
	u8 probe[4] = { 0x00, 0x00, 0x01, 0x01 };
	u8 s;
	int ret;
	unsigned long flags;

	mutex_lock(&rdev->cmd_lock);
	if (rdev->streaming) {
		mutex_unlock(&rdev->cmd_lock);
		return 0;
	}

	spin_lock_irqsave(&rdev->fifo_lock, flags);
	kfifo_reset(&rdev->fifo);
	rdev->last_wp = 0;
	rdev->irq_count = 0;
	rdev->drop_bytes = 0;
	spin_unlock_irqrestore(&rdev->fifo_lock, flags);

	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x01, probe, sizeof(probe));
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x02, probe, sizeof(probe));
	program_hwcfg(rdev);

	s = 1;
	ret = saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	if (ret < 0)
		goto out_unlock;
	s = 2;
	ret = saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	if (ret < 0)
		goto out_stop;
	s = 3;
	WRITE_ONCE(rdev->streaming, true);
	ret = saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	if (ret < 0) {
		WRITE_ONCE(rdev->streaming, false);
		goto out_stop;
	}
	mutex_unlock(&rdev->cmd_lock);
	return 0;

out_stop:
	s = 1;
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	s = 0;
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
out_unlock:
	mutex_unlock(&rdev->cmd_lock);
	return ret;
}

static void rx482_stop_stream(struct rx482_ts_dev *rdev)
{
	u8 s;

	mutex_lock(&rdev->cmd_lock);
	if (!rdev->streaming) {
		mutex_unlock(&rdev->cmd_lock);
		return;
	}
	WRITE_ONCE(rdev->streaming, false);
	wake_up_interruptible(&rdev->wq);

	s = 2;
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	s = 1;
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	s = 0;
	(void)saa_cmd_locked(rdev, 8, SAA_CMD_SET_CUR, 0x03, &s, 1);
	dev_info(&rdev->pdev->dev, "rx482_ts: stopped irqs=%llu drop_bytes=%llu\n",
		 rdev->irq_count, rdev->drop_bytes);
	mutex_unlock(&rdev->cmd_lock);
}

static int rx482_open(struct inode *inode, struct file *filp)
{
	if (!g_ts_dev)
		return -ENODEV;
	if (atomic_cmpxchg(&g_ts_dev->opened, 0, 1) != 0)
		return -EBUSY;
	filp->private_data = g_ts_dev;
	return 0;
}

static int rx482_release(struct inode *inode, struct file *filp)
{
	struct rx482_ts_dev *rdev = filp->private_data;

	if (rdev) {
		rx482_stop_stream(rdev);
		atomic_set(&rdev->opened, 0);
	}
	return 0;
}

static ssize_t rx482_read(struct file *filp, char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	struct rx482_ts_dev *rdev = filp->private_data;
	unsigned int copied = 0;
	int ret;

	if (!rdev)
		return -ENODEV;
	if (count == 0)
		return 0;

	ret = wait_event_interruptible(rdev->wq,
				       !kfifo_is_empty(&rdev->fifo) ||
				       !READ_ONCE(rdev->streaming));
	if (ret)
		return ret;
	if (kfifo_is_empty(&rdev->fifo) && !READ_ONCE(rdev->streaming))
		return 0;

	ret = kfifo_to_user(&rdev->fifo, ubuf, count, &copied);
	return ret ? ret : copied;
}

static long rx482_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct rx482_ts_dev *rdev = filp->private_data;
	struct rx482_comres_req req;
	int ret;

	if (!rdev)
		return -ENODEV;

	switch (cmd) {
	case RX482_IOC_COMRES:
		if (copy_from_user(&req, (void __user *)arg, sizeof(req)))
			return -EFAULT;
		if (req.len > sizeof(req.data))
			return -EINVAL;
		mutex_lock(&rdev->cmd_lock);
		ret = saa_cmd_locked(rdev, req.unit_id, req.command,
				     req.selector, req.data, req.len);
		mutex_unlock(&rdev->cmd_lock);
		if (ret < 0)
			return ret;
		req.out_len = (u16)ret;
		if (copy_to_user((void __user *)arg, &req, sizeof(req)))
			return -EFAULT;
		return 0;
	case RX482_IOC_START:
		return rx482_start_stream(rdev);
	case RX482_IOC_STOP:
		rx482_stop_stream(rdev);
		return 0;
	default:
		return -ENOTTY;
	}
}

static const struct file_operations rx482_fops = {
	.owner = THIS_MODULE,
	.open = rx482_open,
	.release = rx482_release,
	.read = rx482_read,
	.unlocked_ioctl = rx482_ioctl,
};

static int rx482_ts_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct rx482_ts_dev *rdev;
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
	mutex_init(&rdev->cmd_lock);
	spin_lock_init(&rdev->fifo_lock);
	init_waitqueue_head(&rdev->wq);
	atomic_set(&rdev->opened, 0);
	pci_set_drvdata(pdev, rdev);

	if (kfifo_alloc(&rdev->fifo, RX482_FIFO_SZ, GFP_KERNEL)) {
		ret = -ENOMEM;
		goto err_free_dev;
	}

	rdev->bar0 = pci_iomap(pdev, 0, 0);
	if (!rdev->bar0) {
		ret = -ENOMEM;
		goto err_free_fifo;
	}

	for (i = 0; i < RX482_NUM_BUFS; i++) {
		rdev->buf_cpu[i] = dma_alloc_coherent(&pdev->dev, RX482_BUF_ALLOC_SZ,
						      &rdev->buf_dma[i], GFP_KERNEL);
		rdev->pt_cpu[i] = dma_alloc_coherent(&pdev->dev, RX482_PT_ALLOC_SZ,
						     &rdev->pt_dma[i], GFP_KERNEL);
		if (!rdev->buf_cpu[i] || !rdev->pt_cpu[i]) {
			ret = -ENOMEM;
			goto err_free_dma;
		}
		memset(rdev->buf_cpu[i], 0, RX482_BUF_ALLOC_SZ);
		memset(rdev->pt_cpu[i], 0, RX482_PT_ALLOC_SZ);
		for (j = 0; j < RX482_PT_PAGES; j++)
			rdev->pt_cpu[i][j] = cpu_to_le64((u64)rdev->buf_dma[i] + (u64)j * 4096ULL);
	}

	ret = request_irq(pdev->irq, rx482_irq, IRQF_SHARED, "rx482_ts", rdev);
	if (ret)
		goto err_free_dma;

	g_ts_dev = rdev;
	rdev->mdev.minor = MISC_DYNAMIC_MINOR;
	rdev->mdev.name = "rx482_ts0";
	rdev->mdev.fops = &rx482_fops;
	ret = misc_register(&rdev->mdev);
	if (ret) {
		g_ts_dev = NULL;
		free_irq(pdev->irq, rdev);
		goto err_free_dma;
	}
	rdev->mdev_reg = true;
	dev_info(&pdev->dev, "rx482_ts: ready on /dev/rx482_ts0 (irq=%d)\n", pdev->irq);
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
	pci_iounmap(pdev, rdev->bar0);
err_free_fifo:
	kfifo_free(&rdev->fifo);
err_free_dev:
	kfree(rdev);
err_disable:
	pci_disable_device(pdev);
	return ret;
}

static void rx482_ts_remove(struct pci_dev *pdev)
{
	struct rx482_ts_dev *rdev = pci_get_drvdata(pdev);
	int i;

	if (rdev) {
		rx482_stop_stream(rdev);
		if (rdev->mdev_reg) {
			misc_deregister(&rdev->mdev);
			rdev->mdev_reg = false;
		}
		g_ts_dev = NULL;
		free_irq(pdev->irq, rdev);
		for (i = 0; i < RX482_NUM_BUFS; i++) {
			if (rdev->pt_cpu[i])
				dma_free_coherent(&pdev->dev, RX482_PT_ALLOC_SZ,
						  rdev->pt_cpu[i], rdev->pt_dma[i]);
			if (rdev->buf_cpu[i])
				dma_free_coherent(&pdev->dev, RX482_BUF_ALLOC_SZ,
						  rdev->buf_cpu[i], rdev->buf_dma[i]);
		}
		if (rdev->bar0)
			pci_iounmap(pdev, rdev->bar0);
		kfifo_free(&rdev->fifo);
		kfree(rdev);
	}
	pci_disable_device(pdev);
}

static const struct pci_device_id rx482_ts_ids[] = {
	{ PCI_DEVICE_SUB(0x1131, 0x7164, 0x10fc, 0xd052) },
	{ }
};
MODULE_DEVICE_TABLE(pci, rx482_ts_ids);

static struct pci_driver rx482_ts_driver = {
	.name = "rx482_ts",
	.id_table = rx482_ts_ids,
	.probe = rx482_ts_probe,
	.remove = rx482_ts_remove,
};
module_pci_driver(rx482_ts_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("DELL 0RX482 SAA7164 IRQ TS streaming driver");
