// SPDX-License-Identifier: GPL-2.0-or-later OR AGPL-3.0-or-later
/* Cisco AP3G2: P1023 FMan Ethernet through the Linux QMan/BMan APIs. */
#include <linux/module.h>
#include <linux/cache.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/etherdevice.h>
#include <linux/ethtool.h>
#include <linux/hashtable.h>
#include <linux/highmem.h>
#include <linux/if_vlan.h>
#include <linux/iopoll.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/math64.h>
#include <linux/tcp.h>
#include <linux/of_address.h>
#include <linux/of_mdio.h>
#include <linux/prefetch.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>
#include <asm/cacheflush.h>
#include <asm/reg.h>
#include <linux/of_net.h>
#include <linux/phy.h>
#include <linux/platform_device.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <net/page_pool.h>
#include <net/tso.h>
#include <soc/fsl/bman.h>
#include <soc/fsl/qman.h>
#include "fman.h"
#include "p1023_fman_ucode.h"
#include "p1023_fman_ucode_r1_1.h"

#define DRV_NAME "p1023_fman_dpaa"
#define RX_COUNT 1024
#define TXQ_COUNT 4
#define TXQ_SLOTS 128
#define TXQ_SHIFT 7
#define TXQ_MASK (TXQ_SLOTS - 1)
/* Allow full 64 KiB TCP GSO SKBs while keeping >= 2 bursts per TXQ. */
#define TX_GSO_MAX_SEGS 45
#define TXQ_WAKE_THRESH (TXQ_SLOTS - 64)
#define TX_STRIDE 2048
#define TX_STRIDE_SHIFT 11
#define TXQ_ALLOC_SIZE (TXQ_SLOTS * TX_STRIDE)
#define RX_OFFSET 64
#define RX_SIZE 2048
/* Align L3/L4 headers and TCP payload on 4-byte boundaries (NET_IP_ALIGN=2). */
#define TX_OFFSET 66
#define TX_ZC_HEADROOM 72
#define P1023_ZC_MAGIC 0x50313032U
#define FQ_COUNT 5
#define FD_ERRORS 0x070c0000
#define PORT_ENABLE 0x80000000
#define QMI_OFFSET 0x400
#define QMAN_ITPR_MAX 0xfffU
#define QMAN_ITPR_PRESCALE 256ULL

enum { RX_DEFAULT, RX_ERROR, TX_CONFIRM, TX_ERROR, TX_QUEUE };

struct p1023_priv;

struct p1023_fq {
	struct qman_fq fq;
	struct p1023_priv *priv;
	int type;
};

struct p1023_rx_buf {
	struct hlist_node node;
	struct page *page;
	void *data;
	dma_addr_t dma;
};

struct p1023_zc_tag {
	u32 magic;
	u16 qidx;
	u16 sidx;
};

struct p1023_tx_slot {
	struct sk_buff *skb;
	dma_addr_t zc_dma;
	struct qm_fd fd;
	u16 len;
	u16 zc_len;
	u8 in_use;
};

struct p1023_txq {
	u32 prod;
	u32 cons_cached;
	spinlock_t defer_lock;
	u32 hw_prod;
	bool deferred;
	struct page *tx_pages;
	u8 *tx_mem;
	dma_addr_t dma_base;
	dma_addr_t dma_end;
	u32 cons ____cacheline_aligned;
	struct p1023_tx_slot slots[TXQ_SLOTS] ____cacheline_aligned;
} ____cacheline_aligned;

struct p1023_napi {
	struct napi_struct napi;
	struct qman_portal *portal;
	u32 polls, frames, rx_csum;
	u32 tx_eqcr_busy, tx_ring_full, tx_tso_deferred;
	u32 tx_zc_pkts, tx_bounce_pkts, tx_tso_skbs;
	u32 rx_pkts, rx_bytes;
	u32 tx_ok_pkts, tx_ok_bytes;
	u32 tx_done_bytes[TXQ_COUNT];
	u16 tx_done_pkts[TXQ_COUNT];
	u8 tx_done_mask;
	struct p1023_priv *priv;
	struct bm_buffer recycled[8];
	u8 recycled_count, eqcr_pi, eqcr_avail;
	void *eqcr;
	void __iomem *qman_ci;
};

struct p1023_priv {
	struct net_device *ndev;
	struct device *dev;
	void __iomem *fman, *muram, *bmi_rx0, *bmi_tx0, *dtsec0;
	void __iomem *qbman, *bman_ci;
	struct p1023_napi __percpu *pcpu;
	struct bman_pool *pool;
	struct page_pool *page_pool;
	struct p1023_fq fqs[FQ_COUNT];
	struct p1023_rx_buf rx[RX_COUNT];
	DECLARE_HASHTABLE(rx_hash, 10);
	struct p1023_txq txq[TXQ_COUNT];
	atomic_t rx_errors, tx_errors, rx_dropped, tx_dropped;
	u32 fault, svr, ucode_version, qman_clk_hz;
	struct delayed_work recovery;
	struct delayed_work tx_defer_work;
	bool running, initialized;
};

#include "p1023_dpaa_hw.h"

static u32 p1023_itpr_to_usecs(const struct p1023_priv *priv, u32 ticks)
{
	return DIV_ROUND_CLOSEST_ULL((u64)ticks * QMAN_ITPR_PRESCALE * 1000000ULL,
				     priv->qman_clk_hz);
}

static int p1023_usecs_to_itpr(const struct p1023_priv *priv, u32 usecs,
			       u32 *ticks)
{
	u32 max_usecs = p1023_itpr_to_usecs(priv, QMAN_ITPR_MAX);
	u64 scaled;
	if (usecs > max_usecs)
		return -EINVAL;
	scaled = DIV_ROUND_CLOSEST_ULL((u64)usecs * priv->qman_clk_hz,
				       QMAN_ITPR_PRESCALE * 1000000ULL);
	if (scaled > QMAN_ITPR_MAX)
		return -EINVAL;
	*ticks = scaled;
	return 0;
}

static u32 p1023_tx_pending(struct p1023_priv *priv)
{
	u32 pending = 0;
	int i;

	for (i = 0; i < TXQ_COUNT; i++) {
		/* Read consumer before producer so concurrent progress cannot underflow. */
		u32 cons = smp_load_acquire(&priv->txq[i].cons);
		/* Pair with release stores to prod so pending never undercounts. */
		u32 prod = smp_load_acquire(&priv->txq[i].prod);

		pending += prod - cons;
	}
	return pending;
}

static u32 p1023_tx_eqcr_busy_count(struct p1023_priv *priv)
{
	u32 total = 0;
	int cpu;

	for_each_cpu(cpu, qman_affine_cpus())
		total += READ_ONCE(per_cpu_ptr(priv->pcpu, cpu)->tx_eqcr_busy);
	return total;
}

static u32 p1023_tx_ring_full_count(struct p1023_priv *priv)
{
	u32 total = 0;
	int cpu;

	for_each_cpu(cpu, qman_affine_cpus())
		total += READ_ONCE(per_cpu_ptr(priv->pcpu, cpu)->tx_ring_full);
	return total;
}

static u32 p1023_tx_tso_deferred_count(struct p1023_priv *priv)
{
	u32 total = 0;
	int cpu;

	for_each_cpu(cpu, qman_affine_cpus())
		total += READ_ONCE(per_cpu_ptr(priv->pcpu, cpu)->tx_tso_deferred);
	return total;
}

static u32 p1023_tx_busy_count(struct p1023_priv *priv)
{
	return p1023_tx_eqcr_busy_count(priv) + p1023_tx_ring_full_count(priv);
}

static bool p1023_is_tx_bounce_dma(struct p1023_priv *priv, dma_addr_t addr)
{
	unsigned int i;

	for (i = 0; i < TXQ_COUNT; i++)
		if (addr >= priv->txq[i].dma_base &&
		    addr < priv->txq[i].dma_end)
			return true;
	return false;
}

static void p1023_recover(struct work_struct *work)
{
	struct p1023_priv *priv = container_of(to_delayed_work(work),
					       struct p1023_priv, recovery);

	netdev_err(
		priv->ndev,
		"DPAA fault: pending=%u dma=%08x rx=%08x tx=%08x; restarting\n",
		p1023_tx_pending(priv), ioread32be(priv->fman + FM_DMA_OFF),
		ioread32be(priv->bmi_rx0 + 4), ioread32be(priv->bmi_tx0 + 4));
	/* Queue ownership is uncertain: retain DMA buffers until reset. */
	kernel_restart(NULL);
}

static void p1023_fault(struct p1023_priv *priv, const char *what)
{
	if (!xchg(&priv->fault, true)) {
		unsigned long uptime = ktime_get_boottime_seconds();

		netdev_err(priv->ndev, "%s; scheduling restart\n", what);
		netif_device_detach(priv->ndev);
		iowrite32be(0, priv->dtsec0 + DTSEC_MACCFG1);
		/* Limit a repeatedly failing board to at most one restart per minute. */
		schedule_delayed_work(&priv->recovery,
				      uptime < 60 ? (60 - uptime) * HZ : HZ);
	}
}

static int p1023_stop_port(void __iomem *port, bool tx)
{
	u32 status;
	int ret;

	if (tx) {
		iowrite32be(ioread32be(port + QMI_OFFSET) & ~PORT_ENABLE,
			    port + QMI_OFFSET);
		ret = read_poll_timeout(ioread32be, status, !(status & 0x20000000),
					10, 100000, false, port + QMI_OFFSET + 4);
		if (ret)
			return ret;
	}
	iowrite32be(ioread32be(port) & ~PORT_ENABLE, port);
	return read_poll_timeout(ioread32be, status, !(status & PORT_ENABLE),
				10, 100000, false, port + 4);
}

static int p1023_init_parser(struct p1023_priv *priv)
{
	void __iomem *prs = priv->bmi_rx0 + 0x800;
	u32 status;
	int i, ret;

	/* P1023 parser: the same per-port setup as the NXP FMan driver. */
	iowrite32be(ioread32be(priv->fman + 0xc7844) | 1, priv->fman + 0xc7844);
	iowrite32be(1, prs + 0x3f8);
	ret = read_poll_timeout(ioread32be, status, !(status & 0x100),
				10, 1000, false, prs + 0x3f8);
	if (ret)
		return ret;
	for (i = 0; i < 16; i++) {
		iowrite32be(0, prs + i * 8);
		iowrite32be(0xffffffff, prs + i * 8 + 4);
	}
	iowrite32be(0x80000000, prs + 0xa * 8); /* TCP: exclude Ethernet padding */
	iowrite32be(0x80000000, prs + 0xb * 8); /* UDP: exclude Ethernet padding */
	for (i = 0; i < 8; i++)
		iowrite32be(i < 4 ? 0 : 0xffffffff, priv->bmi_rx0 + 0x40 + i * 4);
	iowrite32be(0, priv->bmi_rx0 + 0x2c); /* parse from Ethernet header */
	iowrite32be(0x00500002, priv->bmi_rx0 + 0x28); /* parser -> BMI enqueue */
	iowrite32be(0, prs + 0x3f8);
	return 0;
}

static void p1023_init_ports(struct p1023_priv *priv)
{
	void __iomem *rx = priv->bmi_rx0, *tx = priv->bmi_tx0;
	unsigned int bpid = bman_get_bpid(priv->pool);
	int i;

	/* Normal BMI path; no independent-mode PRAM or buffer descriptors. */
	iowrite32be(0, rx);
	iowrite32be(0x00100000, rx + 0x08); /* DMA write optimization */
	iowrite32be(0x003f003f, rx + 0x0c); /* 16 KiB priority/threshold */
	iowrite32be(4 << 16, rx + 0x10); /* strip Ethernet FCS */
	iowrite32be(0, rx + 0x14); /* no exported internal context */
	iowrite32be(0, rx + 0x18);
	iowrite32be(RX_OFFSET << 16, rx + 0x1c);
	iowrite32be(0x00440000, rx + 0x20); /* Ethernet hardware parser */
	iowrite32be(0x823c0000, rx + 0x24); /* ordered RX attributes + SYNC */
	iowrite32be(priv->fqs[RX_DEFAULT].fq.fqid, rx + 0x60);
	iowrite32be(priv->fqs[RX_ERROR].fq.fqid, rx + 0x64);
	iowrite32be(0x000c0000,
		    rx + 0x68); /* discard physical/oversized frames */
	iowrite32be(FD_ERRORS, rx + 0x6c);
	iowrite32be(0x00d40000,
		    rx + 0x70); /* QMI enqueue + order restoration */
	iowrite32be(0xc0000000 | (bpid << 16) | RX_SIZE, rx + 0x100);
	for (i = 1; i < 4; i++)
		iowrite32be(0, rx + 0x100 + i * 4);
	iowrite32be(0, rx + 0x180); /* no depletion pause policy */
	iowrite32be(PORT_ENABLE, rx + 0x200);
	iowrite32be(0x10000000, rx + QMI_OFFSET);
	iowrite32be(0x005000c0,
		    rx + QMI_OFFSET + 0x1c); /* release after enqueue */

	iowrite32be(0, tx);
	iowrite32be(0, tx + 0x08);
	iowrite32be(0x00001013, tx + 0x0c);
	iowrite32be(0, tx + 0x10);
	iowrite32be(0x00000202,
		    tx + 0x14); /* parse result: buffer 0 -> IC 32, 32 bytes */
	iowrite32be(0x00580000, tx + 0x18); /* QMI dequeue */
	iowrite32be(0x80000000, tx + 0x1c);
	iowrite32be(priv->fqs[TX_CONFIRM].fq.fqid, tx + 0x20);
	iowrite32be(priv->fqs[TX_ERROR].fq.fqid, tx + 0x24);
	iowrite32be(0x00d40000,
		    tx + 0x28); /* QMI enqueue + order restoration */
	iowrite32be(PORT_ENABLE, tx + 0x200);
	iowrite32be(0x10000000, tx + QMI_OFFSET);
	iowrite32be(0x005002c0, tx + QMI_OFFSET + 0x1c);
	iowrite32be(0x00500274, tx + QMI_OFFSET + 0x2c); /* BMI transmit */
	/* P1023 has no dequeue-prefetch option. Subportal 0, priority order. */
	iowrite32be(0x10000400, tx + QMI_OFFSET + 0x30);
}

static void p1023_complete_tx(struct p1023_priv *priv, struct p1023_napi *np,
			      const struct qm_fd *fd, bool error)
{
	dma_addr_t addr = qm_fd_addr(fd);
	struct p1023_tx_slot *slot;
	struct sk_buff *skb;
	unsigned int qidx, sidx, len;
	bool bounce = false;

	for (qidx = 0; qidx < TXQ_COUNT; qidx++) {
		struct p1023_txq *q = &priv->txq[qidx];

		if (addr >= q->dma_base && addr < q->dma_end) {
			if (unlikely((addr - q->dma_base) & (TX_STRIDE - 1))) {
				p1023_fault(priv,
					    "unknown TX completion address");
				return;
			}
			sidx = (addr - q->dma_base) >> TX_STRIDE_SHIFT;
			slot = &q->slots[sidx];
			/* Pair with producer release when claiming this slot. */
			if (unlikely(!smp_load_acquire(&slot->in_use) ||
				     slot->zc_dma)) {
				p1023_fault(priv, "duplicate TX completion");
				return;
			}
			len = slot->len;
			dma_sync_single_range_for_cpu(priv->dev, addr, 0,
						      TX_OFFSET + len,
						      DMA_TO_DEVICE);
			bounce = true;
			break;
		}
	}
	if (!bounce) {
		struct p1023_zc_tag *tag;
		u8 *base;

		if (unlikely((addr & 31) || !pfn_valid(PFN_DOWN(addr)))) {
			p1023_fault(priv, "unknown TX completion address");
			return;
		}
		base = phys_to_virt(addr);
		tag = (struct p1023_zc_tag *)(base + 32);
		if (unlikely(tag->magic != P1023_ZC_MAGIC ||
			     tag->qidx >= TXQ_COUNT ||
			     tag->sidx >= TXQ_SLOTS)) {
			p1023_fault(priv, "unknown TX completion address");
			return;
		}
		qidx = tag->qidx;
		sidx = tag->sidx;
		slot = &priv->txq[qidx].slots[sidx];
		/* Pair with producer release when claiming this slot. */
		if (unlikely(!smp_load_acquire(&slot->in_use) ||
			     slot->zc_dma != addr)) {
			p1023_fault(priv, "duplicate TX completion");
			return;
		}
		len = slot->len;
		dma_unmap_single(priv->dev, addr, slot->zc_len, DMA_TO_DEVICE);
		tag->magic = 0;
		slot->zc_dma = 0;
	}
	skb = slot->skb;
	slot->skb = NULL;
	/* Publish slot release before consumer index update in p1023_poll(). */
	smp_store_release(&slot->in_use, 0);
	np->tx_done_mask |= BIT(qidx);
	np->tx_done_pkts[qidx]++;
	np->tx_done_bytes[qidx] += len;
	if (unlikely(error)) {
		atomic_inc(&priv->tx_errors);
	} else {
		np->tx_ok_pkts++;
		np->tx_ok_bytes += len;
	}
	if (likely(skb))
		napi_consume_skb(skb, 64);
}

static void p1023_recycle_rx(struct p1023_napi *np)
{
	int ret;

	if (!np->recycled_count)
		return;
	ret = bman_release(np->priv->pool, np->recycled, np->recycled_count);
	np->recycled_count = 0;
	if (ret)
		p1023_fault(np->priv, "BMan RX buffer return failed");
}

static void p1023_receive(struct p1023_priv *priv, struct p1023_napi *np,
			   const struct qm_fd *fd, bool error)
{
	struct p1023_rx_buf *buf;
	struct sk_buff *skb;
	struct page *replacement;
	dma_addr_t addr = qm_fd_addr(fd);
	unsigned int offset = qm_fd_get_offset(fd), len = qm_fd_get_length(fd);

	hash_for_each_possible(priv->rx_hash, buf, node, addr) {
		if (buf->dma != addr)
			continue;
		if (unlikely(error || qm_fd_get_format(fd) != qm_fd_contig ||
			     len < ETH_HLEN || offset + len > RX_SIZE)) {
			atomic_inc(&priv->rx_errors);
			goto recycle;
		}
		if (unlikely(!READ_ONCE(priv->running) || priv->fault))
			goto recycle;
		/* The stack keeps this page; BMan gets a replacement before reuse. */
		replacement = page_pool_dev_alloc_pages(priv->page_pool);
		if (unlikely(!replacement)) {
			atomic_inc(&priv->rx_dropped);
			goto recycle;
		}
		dma_sync_single_range_for_cpu(priv->dev, addr, offset, len,
					      DMA_FROM_DEVICE);
		prefetch(buf->data + offset);
		skb = napi_build_skb(buf->data, PAGE_SIZE);
		if (unlikely(!skb)) {
			page_pool_recycle_direct(priv->page_pool, replacement);
			dma_sync_single_range_for_device(priv->dev, addr, offset, len,
							 DMA_FROM_DEVICE);
			atomic_inc(&priv->rx_dropped);
			goto recycle;
		}
		skb_reserve(skb, offset);
		skb_put(skb, len);
		skb_mark_for_recycle(skb);
		hash_del(&buf->node);
		buf->page = replacement;
		buf->data = page_address(replacement);
		buf->dma = page_pool_get_dma_addr(replacement);
		hash_add(priv->rx_hash, &buf->node, buf->dma);
		addr = buf->dma;
		skb->protocol = eth_type_trans(skb, priv->ndev);
		if ((priv->ndev->features & NETIF_F_RXCSUM) &&
		    (be32_to_cpu(fd->status) & 4) &&
		    !(be32_to_cpu(fd->status) & 0xe8)) {
			skb->ip_summed = CHECKSUM_UNNECESSARY;
			np->rx_csum++;
		}
		np->rx_pkts++;
		np->rx_bytes += len;
		napi_gro_receive(&np->napi, skb);
recycle:
		bm_buffer_set64(&np->recycled[np->recycled_count++], addr);
		if (np->recycled_count == ARRAY_SIZE(np->recycled))
			p1023_recycle_rx(np);
		return;
	}
	netdev_err(priv->ndev, "RX FD addr=%pad bpid=%u cfg=%08x status=%08x\n",
		   &addr, fd->bpid, be32_to_cpu(fd->cfg), be32_to_cpu(fd->status));
	p1023_fault(priv, "unknown RX buffer address");
}

static enum qman_cb_dqrr_result p1023_dqrr(struct qman_portal *portal,
					   struct qman_fq *fq,
					   const struct qm_dqrr_entry *dq,
					   bool sched_napi)
{
	struct p1023_fq *queue = container_of(fq, struct p1023_fq, fq);
	struct p1023_priv *priv = queue->priv;
	struct p1023_napi *np = this_cpu_ptr(priv->pcpu);
	bool error = be32_to_cpu(dq->fd.status) & FD_ERRORS;

	if (unlikely(np->portal != portal)) {
		qman_p_irqsource_remove(portal, QM_PIRQ_DQRI);
		p1023_fault(priv, "unexpected QMan portal CPU");
		return qman_cb_dqrr_stop;
	}
	if (sched_napi) {
		qman_p_irqsource_remove(portal, QM_PIRQ_DQRI);
		napi_schedule(&np->napi);
		return qman_cb_dqrr_stop;
	}
	if (queue->type == RX_DEFAULT || queue->type == RX_ERROR)
		p1023_receive(priv, np, &dq->fd,
			      error || queue->type == RX_ERROR);
	else
		p1023_complete_tx(priv, np, &dq->fd,
				  error || queue->type == TX_ERROR);
	return qman_cb_dqrr_consume;
}

static void p1023_ern(struct qman_portal *portal, struct qman_fq *fq,
		       const union qm_mr_entry *msg)
{
	struct p1023_fq *queue = container_of(fq, struct p1023_fq, fq);

	/* TX_QUEUE has no tail-drop or congestion group: ERN is unexpected. */
	p1023_fault(queue->priv, "unexpected TX enqueue rejection");
}

static bool p1023_drain_deferred_tx(struct p1023_priv *priv);

static int p1023_poll(struct napi_struct *napi, int budget)
{
	struct p1023_napi *np = container_of(napi, struct p1023_napi, napi);
	struct p1023_priv *priv = np->priv;
	int done = qman_p_poll_dqrr(np->portal, budget);

	p1023_recycle_rx(np);
	if (np->rx_pkts) {
		struct pcpu_sw_netstats *tstats =
			this_cpu_ptr(priv->ndev->tstats);
		unsigned long flags;

		flags = u64_stats_update_begin_irqsave(&tstats->syncp);
		tstats->rx_packets += np->rx_pkts;
		tstats->rx_bytes += np->rx_bytes;
		u64_stats_update_end_irqrestore(&tstats->syncp, flags);
		np->rx_pkts = 0;
		np->rx_bytes = 0;
	}
	if (np->tx_done_mask) {
		unsigned int qidx;
		u8 mask = np->tx_done_mask;

		np->tx_done_mask = 0;
		for (qidx = 0; mask; qidx++, mask >>= 1) {
			struct p1023_txq *q;
			struct netdev_queue *txq;
			u32 cons, prod;

			if (!(mask & 1))
				continue;
			q = &priv->txq[qidx];
			txq = netdev_get_tx_queue(priv->ndev, qidx);
			cons = q->cons;
			/* Observe producer updates before scanning released slots. */
			prod = smp_load_acquire(&q->prod);
			while (cons != prod &&
			       !READ_ONCE(q->slots[cons & TXQ_MASK].in_use))
				cons++;
			/* Publish completed slots to p1023_xmit() before wake. */
			smp_store_release(&q->cons, cons);
			netdev_tx_completed_queue(txq, np->tx_done_pkts[qidx],
						  np->tx_done_bytes[qidx]);
			np->tx_done_pkts[qidx] = 0;
			np->tx_done_bytes[qidx] = 0;
		}
		if (unlikely(p1023_drain_deferred_tx(priv)) &&
		    READ_ONCE(priv->running) && !READ_ONCE(priv->fault))
			schedule_delayed_work_on(
				cpumask_last(qman_affine_cpus()),
				&priv->tx_defer_work, 1);
		/* Order cons and deferred updates before waking any stopped TXQ. */
		smp_mb();
		if (READ_ONCE(priv->running) && !READ_ONCE(priv->fault)) {
			for (qidx = 0; qidx < TXQ_COUNT; qidx++) {
				struct p1023_txq *q = &priv->txq[qidx];
				struct netdev_queue *txq =
					netdev_get_tx_queue(priv->ndev, qidx);

				if (unlikely(netif_tx_queue_stopped(txq)) &&
				    !READ_ONCE(q->deferred) &&
				    (READ_ONCE(q->prod) - READ_ONCE(q->cons)) <
				    TXQ_WAKE_THRESH)
					netif_tx_wake_queue(txq);
			}
		}
		if (np->tx_ok_pkts) {
			dev_sw_netstats_tx_add(priv->ndev, np->tx_ok_pkts,
					       np->tx_ok_bytes);
			np->tx_ok_pkts = 0;
			np->tx_ok_bytes = 0;
		}
	}
	np->polls++;
	np->frames += done;
	if (done < budget && napi_complete_done(napi, done))
		qman_p_irqsource_add(np->portal, QM_PIRQ_DQRI);
	return done;
}

static int p1023_create_fqs(struct p1023_priv *priv)
{
	struct qm_mcc_initfq init = {};
	struct p1023_fq *queue;
	u32 flags;
	u16 fq_ctrl;
	int i, ret, channel, wq;

	for (i = 0; i < FQ_COUNT; i++) {
		queue = &priv->fqs[i];
		queue->priv = priv;
		queue->type = i;
		queue->fq.cb.dqrr = p1023_dqrr;
		queue->fq.cb.ern = p1023_ern;
		flags = QMAN_FQ_FLAG_DYNAMIC_FQID;
		flags |= i == TX_QUEUE ? QMAN_FQ_FLAG_TO_DCPORTAL :
					 QMAN_FQ_FLAG_NO_ENQUEUE;
		ret = qman_create_fq(0, flags, &queue->fq);
		if (ret)
			goto unwind;
		init.we_mask = cpu_to_be16(QM_INITFQ_WE_DESTWQ |
					   QM_INITFQ_WE_FQCTRL);
		fq_ctrl = QM_FQCTRL_PREFERINCACHE;
		wq = 4;
		if (i == TX_QUEUE) {
			channel = 0x40;
		} else if (i == TX_CONFIRM || i == TX_ERROR) {
			channel = qman_affine_channel(
				cpumask_last(qman_affine_cpus()));
			if (i == TX_CONFIRM) {
				fq_ctrl |= QM_FQCTRL_AVOIDBLOCK;
				wq = 1;
			}
		} else {
			channel = qman_affine_channel(
				cpumask_first(qman_affine_cpus()));
			if (i == RX_DEFAULT) {
				fq_ctrl |= QM_FQCTRL_HOLDACTIVE;
				wq = 6;
			}
		}
		init.fqd.fq_ctrl = cpu_to_be16(fq_ctrl);
		qm_fqd_set_destwq(&init.fqd, channel, wq);
		/* Keep queues parked until all allocation/registration has succeeded. */
		ret = qman_init_fq(&queue->fq, 0, &init);
		if (ret) {
			qman_destroy_fq(&queue->fq);
			goto unwind;
		}
	}
	return 0;
unwind:
	while (--i >= 0)
		qman_destroy_fq(&priv->fqs[i].fq);
	return ret;
}

static void p1023_free_buffers(struct p1023_priv *priv)
{
	int i;

	for (i = 0; i < RX_COUNT; i++)
		if (priv->rx[i].page)
			page_pool_put_full_page(priv->page_pool, priv->rx[i].page, false);
	page_pool_destroy(priv->page_pool);
	for (i = 0; i < TXQ_COUNT; i++) {
		struct p1023_txq *q = &priv->txq[i];

		if (q->tx_pages) {
			dma_unmap_single(priv->dev, q->dma_base,
					 TXQ_ALLOC_SIZE, DMA_TO_DEVICE);
			__free_pages(q->tx_pages, get_order(TXQ_ALLOC_SIZE));
			q->tx_pages = NULL;
			q->tx_mem = NULL;
			q->dma_base = 0;
			q->dma_end = 0;
		}
	}
}

static int p1023_alloc_buffers(struct p1023_priv *priv)
{
	struct page_pool_params params = {
		.flags = PP_FLAG_DMA_MAP | PP_FLAG_DMA_SYNC_DEV,
		.pool_size = RX_COUNT,
		.nid = NUMA_NO_NODE,
		.dev = priv->dev,
		.dma_dir = DMA_FROM_DEVICE,
		.offset = RX_OFFSET,
		.max_len = RX_SIZE - RX_OFFSET,
	};
	struct p1023_rx_buf *buf;
	int i;

	BUILD_BUG_ON(SKB_WITH_OVERHEAD(PAGE_SIZE) < RX_SIZE);
	BUILD_BUG_ON(!is_power_of_2(TXQ_COUNT));
	BUILD_BUG_ON(TXQ_SLOTS != (1U << TXQ_SHIFT));
	BUILD_BUG_ON(TX_STRIDE != (1U << TX_STRIDE_SHIFT));
	priv->page_pool = page_pool_create(&params);
	if (IS_ERR(priv->page_pool))
		return PTR_ERR(priv->page_pool);
	for (i = 0; i < RX_COUNT; i++) {
		buf = &priv->rx[i];
		buf->page = page_pool_alloc_pages(priv->page_pool, GFP_KERNEL);
		if (!buf->page)
			goto fail;
		buf->data = page_address(buf->page);
		buf->dma = page_pool_get_dma_addr(buf->page);
		hash_add(priv->rx_hash, &buf->node, buf->dma);
	}

	for (i = 0; i < TXQ_COUNT; i++) {
		struct p1023_txq *q = &priv->txq[i];

		q->tx_pages = alloc_pages(GFP_KERNEL | __GFP_ZERO,
					  get_order(TXQ_ALLOC_SIZE));
		if (!q->tx_pages)
			goto fail;
		q->tx_mem = page_address(q->tx_pages);
		q->dma_base = dma_map_single(priv->dev, q->tx_mem,
					     TXQ_ALLOC_SIZE, DMA_TO_DEVICE);
		if (dma_mapping_error(priv->dev, q->dma_base)) {
			__free_pages(q->tx_pages, get_order(TXQ_ALLOC_SIZE));
			q->tx_pages = NULL;
			q->tx_mem = NULL;
			q->dma_base = 0;
			goto fail;
		}
		q->dma_end = q->dma_base + TXQ_ALLOC_SIZE;
		dma_sync_single_for_cpu(priv->dev, q->dma_base, TXQ_ALLOC_SIZE,
					DMA_TO_DEVICE);
	}
	return 0;
fail:
	p1023_free_buffers(priv);
	return -ENOMEM;
}

static int p1023_tx_csum(struct sk_buff *skb, struct fman_prs_result *prs,
			  struct qm_fd *fd)
{
	u16 protocol = ntohs(vlan_get_protocol(skb));
	u8 l4;

	BUILD_BUG_ON(sizeof(*prs) != 32);
	BUILD_BUG_ON(L1_CACHE_BYTES != 32);

	if (skb->ip_summed != CHECKSUM_PARTIAL)
		return 0;
	if (skb->encapsulation)
		return skb_checksum_help(skb);
	if (protocol == ETH_P_IP)
		l4 = ip_hdr(skb)->protocol;
	else if (protocol == ETH_P_IPV6)
		l4 = ipv6_hdr(skb)->nexthdr;
	else
		return skb_checksum_help(skb);
	if ((l4 != IPPROTO_TCP && l4 != IPPROTO_UDP) ||
	    skb_network_offset(skb) > 255 || skb_transport_offset(skb) > 255)
		return skb_checksum_help(skb);

	/* Zero the 32-byte parse-result cache line directly in L1D. */
#ifdef CONFIG_PPC32
	asm volatile("dcbz 0, %0" : : "r"(prs) : "memory");
#else
	memset(prs, 0, sizeof(*prs));
#endif
	prs->l3r = cpu_to_be16(protocol == ETH_P_IP ? 0x8000 : 0x4000);
	prs->l4r = l4 == IPPROTO_TCP ? 0x20 : 0x40;
	prs->ip_off[0] = skb_network_offset(skb);
	prs->l4_off = skb_transport_offset(skb);
	fd->cmd |= cpu_to_be32(FM_FD_CMD_RPD | FM_FD_CMD_DTC);
	return 0;
}

/*
 * Aligned 32-bit copy with dcbz + dcbt for PPC32 e500v2 when dst and src
 * share the same alignment modulo 4 and len >= 64.
 */
static void p1023_copy_aligned(u8 *dst, const u8 *src, unsigned int len)
{
	u32 *d32;
	const u32 *s32;
	unsigned int lead = (4 - ((unsigned long)dst & 3)) & 3;
	unsigned int rem = len;

	BUILD_BUG_ON(L1_CACHE_BYTES != 32);

	if (lead) {
		rem -= lead;
		while (lead--)
			*dst++ = *src++;
	}
	d32 = (u32 *)dst;
	s32 = (const u32 *)src;

	while (((unsigned long)d32 & 31) && rem >= 4) {
		*d32++ = *s32++;
		rem -= 4;
	}

	while (rem >= 32) {
		u32 c0, c1, c2, c3, c4, c5, c6, c7;

#ifdef CONFIG_PPC32
		asm volatile("dcbt 0, %0" : : "r"(s32 + 16));
		asm volatile("dcbz 0, %0" : : "r"(d32) : "memory");
#endif
		c0 = s32[0];
		c1 = s32[1];
		c2 = s32[2];
		c3 = s32[3];
		d32[0] = c0;
		d32[1] = c1;
		d32[2] = c2;
		d32[3] = c3;
		c4 = s32[4];
		c5 = s32[5];
		c6 = s32[6];
		c7 = s32[7];
		d32[4] = c4;
		d32[5] = c5;
		d32[6] = c6;
		d32[7] = c7;
		s32 += 8;
		d32 += 8;
		rem -= 32;
	}

	while (rem >= 4) {
		*d32++ = *s32++;
		rem -= 4;
	}

	if (rem) {
		dst = (u8 *)d32;
		src = (const u8 *)s32;
		while (rem--)
			*dst++ = *src++;
	}
}

static void p1023_copy_shift2_core(u32 *d32, const u32 *s32, u32 prev,
				   unsigned int rem)
{
	u8 *dst;

	BUILD_BUG_ON(!IS_ENABLED(CONFIG_CPU_BIG_ENDIAN));
	BUILD_BUG_ON(L1_CACHE_BYTES != 32);

	while (((unsigned long)d32 & 31) && rem >= 4) {
		u32 cur = *s32++;

		*d32++ = (prev << 16) | (cur >> 16);
		prev = cur;
		rem -= 4;
	}

	while (rem >= 32) {
		u32 c0, c1, c2, c3, c4, c5, c6, c7;

#ifdef CONFIG_PPC32
		asm volatile("dcbt 0, %0" : : "r"(s32 + 16));
		asm volatile("dcbz 0, %0" : : "r"(d32) : "memory");
#endif
		c0 = s32[0];
		c1 = s32[1];
		c2 = s32[2];
		c3 = s32[3];
		d32[0] = (prev << 16) | (c0 >> 16);
		d32[1] = (c0 << 16) | (c1 >> 16);
		d32[2] = (c1 << 16) | (c2 >> 16);
		d32[3] = (c2 << 16) | (c3 >> 16);
		c4 = s32[4];
		c5 = s32[5];
		c6 = s32[6];
		c7 = s32[7];
		d32[4] = (c3 << 16) | (c4 >> 16);
		d32[5] = (c4 << 16) | (c5 >> 16);
		d32[6] = (c5 << 16) | (c6 >> 16);
		d32[7] = (c6 << 16) | (c7 >> 16);
		prev = c7;
		s32 += 8;
		d32 += 8;
		rem -= 32;
	}

	while (rem >= 4) {
		u32 cur = *s32++;

		*d32++ = (prev << 16) | (cur >> 16);
		prev = cur;
		rem -= 4;
	}

	dst = (u8 *)d32;
	*(u16 *)dst = (u16)prev;
	dst += 2;
	if (rem)
		memcpy(dst, s32, rem);
}

static void p1023_copy_shift2(u8 *dst, const u8 *src, unsigned int len)
{
	const u32 *s32 = (const u32 *)src;
	u32 prev = *s32++;

	*(u16 *)dst = (u16)(prev >> 16);
	p1023_copy_shift2_core((u32 *)(dst + 2), s32, prev, len - 4);
}

static void p1023_copy_shift2_src2(u8 *dst, const u8 *src, unsigned int len)
{
	p1023_copy_shift2_core((u32 *)dst, (const u32 *)(src + 2),
			       *(const u16 *)src, len - 2);
}

static inline void p1023_copy_fast(u8 *dst, const u8 *src, unsigned int len)
{
	if (likely(len >= 64)) {
		if (likely((((unsigned long)dst ^ (unsigned long)src) & 3) == 0)) {
			p1023_copy_aligned(dst, src, len);
			return;
		}
		if ((((unsigned long)dst & 3) == 2) &&
		    (((unsigned long)src & 3) == 0)) {
			p1023_copy_shift2(dst, src, len);
			return;
		}
		if ((((unsigned long)dst & 3) == 0) &&
		    (((unsigned long)src & 3) == 2)) {
			p1023_copy_shift2_src2(dst, src, len);
			return;
		}
	}
	memcpy(dst, src, len);
}

static int p1023_copy_skb(const struct sk_buff *skb, u8 *tx_buf)
{
	unsigned int headlen = skb_headlen(skb);
	u8 *dst = tx_buf + TX_OFFSET;
	int i, nr_frags;

	if (unlikely(skb_has_frag_list(skb)))
		return skb_copy_bits(skb, 0, dst, skb->len);

#ifdef CONFIG_PPC32
	/* Pre-allocate the first TX cache line containing TX_OFFSET (66). */
	asm volatile("dcbz 0, %0" : : "r"(tx_buf + 64) : "memory");
#endif
	if (!skb_is_nonlinear(skb)) {
		p1023_copy_fast(dst, skb->data, headlen);
		return 0;
	}

	p1023_copy_fast(dst, skb->data, headlen);
	dst += headlen;
	nr_frags = skb_shinfo(skb)->nr_frags;
	for (i = 0; i < nr_frags; i++) {
		const skb_frag_t *frag = &skb_shinfo(skb)->frags[i];
		struct page *page = skb_frag_page(frag);
		unsigned int flen = skb_frag_size(frag);
		const u8 *src;

		if (unlikely(PageHighMem(page))) {
			void *vaddr = kmap_atomic(page);

			memcpy(dst, vaddr + skb_frag_off(frag), flen);
			kunmap_atomic(vaddr);
		} else {
			src = (const u8 *)page_address(page) +
			      skb_frag_off(frag);
			p1023_copy_fast(dst, src, flen);
		}
		dst += flen;
	}
	return 0;
}

/* The board uses these EQCRs exclusively; never mix with qman_enqueue().
 * P1023 CI layout: PI +0, CI +4. Each 64-byte entry spans two cache lines.
 */
struct p1023_eqcr_entry {
	u8 verb, dca;
	__be16 seqnum;
	__be32 reserved, fqid, tag;
	struct qm_fd fd;
	u8 padding[32];
};

static inline void p1023_inc_ring_full(struct p1023_priv *priv)
{
	struct p1023_napi *np = this_cpu_ptr(priv->pcpu);

	WRITE_ONCE(np->tx_ring_full, np->tx_ring_full + 1);
}

static bool p1023_eqcr_avail(struct p1023_napi *np, unsigned int needed)
{
	u8 ci;

	if (likely(np->eqcr_avail >= needed))
		return true;
	ci = ioread32be(np->qman_ci + 4) & 7;
	np->eqcr_avail = 7 - ((np->eqcr_pi - ci) & 7);
	if (unlikely(np->eqcr_avail < needed)) {
		WRITE_ONCE(np->tx_eqcr_busy, np->tx_eqcr_busy + 1);
		return false;
	}
	return true;
}

static void p1023_stop_txq_if_pending(struct p1023_priv *priv,
				      struct netdev_queue *txq)
{
	if (p1023_tx_pending(priv)) {
		netif_tx_stop_queue(txq);
		/* Order queue stop before re-checking pending TX frames. */
		smp_mb();
		if (!p1023_tx_pending(priv))
			netif_tx_wake_queue(txq);
	}
}

static void p1023_maybe_stop_txq(struct p1023_priv *priv,
				 struct netdev_queue *txq,
				 struct p1023_txq *q, u32 prod)
{
	if (unlikely(prod - q->cons_cached + TX_GSO_MAX_SEGS > TXQ_SLOTS)) {
		/* Pair with consumer release before reusing completed slots. */
		q->cons_cached = smp_load_acquire(&q->cons);
		if (unlikely(prod - q->cons_cached + TX_GSO_MAX_SEGS >
			     TXQ_SLOTS)) {
			netif_tx_stop_queue(txq);
			/* Order queue stop before re-checking consumer progress. */
			smp_mb();
			/* Pair with consumer release before reusing completed slots. */
			q->cons_cached = smp_load_acquire(&q->cons);
			if (prod - q->cons_cached < TXQ_WAKE_THRESH)
				netif_tx_wake_queue(txq);
			else
				p1023_inc_ring_full(priv);
		}
	}
}

static void p1023_enqueue_commit(struct p1023_priv *priv,
				 struct p1023_napi *np,
				 const struct qm_fd *fd)
{
	struct p1023_eqcr_entry *entry = np->eqcr + (np->eqcr_pi & 7) * 64;

	BUILD_BUG_ON(sizeof(*entry) != 64);
	BUILD_BUG_ON(BITS_PER_LONG != 32);
	/* Only bytes 0..31 contain command data; the reserved tail stays zero. */
	entry->dca = 0;
	entry->seqnum = 0;
	entry->reserved = 0;
	entry->fqid = cpu_to_be32(priv->fqs[TX_QUEUE].fq.fqid);
	entry->tag = cpu_to_be32((u32)&priv->fqs[TX_QUEUE].fq);
	entry->fd = *fd;
	barrier();
	WRITE_ONCE(entry->verb, 1 | ((np->eqcr_pi & 8) ? 0x80 : 0));
#ifdef CONFIG_PPC32
	asm volatile("dcbf 0, %0; sync" : : "r"(entry) : "memory");
#else
	flush_dcache_range((unsigned long)entry, (unsigned long)entry + 32);
#endif
	np->eqcr_pi = (np->eqcr_pi + 1) & 15;
	np->eqcr_avail--;
}

static bool p1023_drain_deferred_txq(struct p1023_priv *priv,
				     unsigned int qidx)
{
	struct p1023_txq *q = &priv->txq[qidx];
	struct p1023_napi *np;
	unsigned long flags;
	bool still_deferred = false;

	if (likely(!READ_ONCE(q->deferred)))
		return false;

	spin_lock_irqsave(&q->defer_lock, flags);
	if (q->deferred) {
		u32 hw = q->hw_prod;
		/* Observe prepared deferred FDs before reading slot->fd. */
		u32 sw = smp_load_acquire(&q->prod);

		np = this_cpu_ptr(priv->pcpu);
		while (hw != sw) {
			if (unlikely(!p1023_eqcr_avail(np, 1))) {
				still_deferred = true;
				break;
			}
			p1023_enqueue_commit(priv, np,
					     &q->slots[hw & TXQ_MASK].fd);
			hw++;
		}
		q->hw_prod = hw;
		if (hw == sw) {
			/* Order final EQCR commit before clearing deferred. */
			smp_store_release(&q->deferred, false);
		}
	}
	spin_unlock_irqrestore(&q->defer_lock, flags);
	return still_deferred;
}

static bool p1023_drain_deferred_tx(struct p1023_priv *priv)
{
	unsigned int qidx;
	bool pending = false;

	for (qidx = 0; qidx < TXQ_COUNT; qidx++)
		if (unlikely(READ_ONCE(priv->txq[qidx].deferred)))
			pending |= p1023_drain_deferred_txq(priv, qidx);
	return pending;
}

static void p1023_tx_defer_work_fn(struct work_struct *work)
{
	struct p1023_priv *priv = container_of(to_delayed_work(work),
					       struct p1023_priv,
					       tx_defer_work);
	unsigned int qidx;

	if (!READ_ONCE(priv->running) || READ_ONCE(priv->fault))
		return;
	if (p1023_drain_deferred_tx(priv)) {
		schedule_delayed_work_on(cpumask_last(qman_affine_cpus()),
					 &priv->tx_defer_work, 1);
		return;
	}
	/* Order deferred clear before waking stopped queues. */
	smp_mb();
	for (qidx = 0; qidx < TXQ_COUNT; qidx++) {
		struct p1023_txq *q = &priv->txq[qidx];
		struct netdev_queue *txq =
			netdev_get_tx_queue(priv->ndev, qidx);

		if (unlikely(netif_tx_queue_stopped(txq)) &&
		    !READ_ONCE(q->deferred) &&
		    (READ_ONCE(q->prod) - READ_ONCE(q->cons)) < TXQ_WAKE_THRESH)
			netif_tx_wake_queue(txq);
	}
}

static netdev_features_t p1023_features_check(struct sk_buff *skb,
					      struct net_device *ndev,
					      netdev_features_t features)
{
	features = vlan_features_check(skb, features);
	if (skb_is_gso(skb)) {
		unsigned int hdr_len;

		if (skb->encapsulation || skb_has_frag_list(skb) ||
		    !skb_is_gso_tcp(skb) ||
		    !skb_shinfo(skb)->gso_size ||
		    (skb_shinfo(skb)->gso_type & SKB_GSO_TCP_ECN) ||
		    skb_shinfo(skb)->gso_segs > TX_GSO_MAX_SEGS ||
		    skb_network_offset(skb) > 255 ||
		    skb_transport_offset(skb) > 255)
			return features & ~NETIF_F_GSO_MASK;
		hdr_len = skb_transport_offset(skb) + tcp_hdrlen(skb);
		if (hdr_len + skb_shinfo(skb)->gso_size >
		    TX_STRIDE - TX_OFFSET)
			return features & ~NETIF_F_GSO_MASK;
	}
	return features;
}

static unsigned int p1023_build_tso_seg(struct p1023_priv *priv,
					struct p1023_txq *q,
					struct sk_buff *skb,
					struct tso_t *tso,
					unsigned int sidx,
					unsigned int hdr_len,
					unsigned int data_len,
					bool is_last, __be16 l3r,
					u8 l3_off, u8 l4_off,
					__be32 fd_cmd_base,
					struct qm_fd *fd,
					dma_addr_t *dma_out)
{
	unsigned int seg_len = hdr_len + data_len;
	u8 *tx_buf = q->tx_mem + (sidx << TX_STRIDE_SHIFT);
	dma_addr_t dma = q->dma_base + (sidx << TX_STRIDE_SHIFT);
	struct fman_prs_result *prs = (struct fman_prs_result *)tx_buf;
	u8 *dst = tx_buf + TX_OFFSET + hdr_len;
	unsigned int rem = data_len;

	/* Zero parse result and pre-allocate TX header lines in L1D. */
#ifdef CONFIG_PPC32
	asm volatile("dcbz 0, %0" : : "r"(prs) : "memory");
	asm volatile("dcbz 0, %0" : : "r"(tx_buf + 64) : "memory");
	asm volatile("dcbz 0, %0" : : "r"(tx_buf + 96) : "memory");
	asm volatile("dcbz 0, %0" : : "r"(tx_buf + 128) : "memory");
#else
	memset(prs, 0, sizeof(*prs));
#endif
	prs->l3r = l3r;
	prs->l4r = 0x20;
	prs->ip_off[0] = l3_off;
	prs->l4_off = l4_off;

	tso_build_hdr(skb, tx_buf + TX_OFFSET, tso, data_len, is_last);
	while (rem > 0) {
		unsigned int chunk = min_t(unsigned int, tso->size, rem);

		p1023_copy_fast(dst, tso->data, chunk);
		dst += chunk;
		rem -= chunk;
		tso_build_data(skb, tso, chunk);
	}

	memset(fd, 0, sizeof(*fd));
	qm_fd_addr_set64(fd, dma);
	qm_fd_set_contig(fd, TX_OFFSET, seg_len);
	fd->bpid = 0xff;
	fd->cmd = fd_cmd_base;
	dma_sync_single_range_for_device(priv->dev, dma, 0,
					 TX_OFFSET + seg_len, DMA_TO_DEVICE);
	*dma_out = dma;
	return seg_len;
}

static netdev_tx_t p1023_xmit_tso(struct sk_buff *skb, struct net_device *ndev,
				  u16 qidx, struct netdev_queue *txq,
				  struct p1023_txq *q)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct tso_t tso;
	unsigned int hdr_len = tso_start(skb, &tso);
	unsigned int mss = skb_shinfo(skb)->gso_size;
	unsigned int total_len, nr_segs;
	u8 l3_off = skb_network_offset(skb);
	u8 l4_off = skb_transport_offset(skb);
	__be16 l3r = tso.ipv6 ? cpu_to_be16(0x4000) : cpu_to_be16(0x8000);
	__be32 fd_cmd_base = cpu_to_be32(FM_FD_CMD_FCO | FM_FD_CMD_RPD |
					 FM_FD_CMD_DTC |
					 priv->fqs[TX_CONFIRM].fq.fqid);
	u32 prod = q->prod;
	struct p1023_napi *np;
	unsigned long flags;
	unsigned int seg;

	if (unlikely(!mss || skb->len <= hdr_len)) {
		atomic_inc(&priv->tx_dropped);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}
	total_len = skb->len - hdr_len;
	nr_segs = DIV_ROUND_UP(total_len, mss);
	if (unlikely(!nr_segs || nr_segs > TX_GSO_MAX_SEGS)) {
		atomic_inc(&priv->tx_dropped);
		dev_kfree_skb_any(skb);
		return NETDEV_TX_OK;
	}

	if (unlikely(READ_ONCE(q->deferred))) {
		netif_tx_stop_queue(txq);
		/* Order queue stop before re-checking deferred flag. */
		smp_mb();
		if (!READ_ONCE(q->deferred)) {
			netif_tx_wake_queue(txq);
		} else {
			p1023_inc_ring_full(priv);
			return NETDEV_TX_BUSY;
		}
	}

	if (unlikely(prod - q->cons_cached + nr_segs > TXQ_SLOTS)) {
		/* Refresh cached consumer index when space appears insufficient. */
		q->cons_cached = smp_load_acquire(&q->cons);
		if (unlikely(prod - q->cons_cached + nr_segs > TXQ_SLOTS)) {
			netif_tx_stop_queue(txq);
			/* Order queue stop before re-checking consumer progress. */
			smp_mb();
			/* Pair with consumer release before reusing completed slots. */
			q->cons_cached = smp_load_acquire(&q->cons);
			if (prod - q->cons_cached + nr_segs <= TXQ_SLOTS) {
				netif_tx_wake_queue(txq);
			} else {
				p1023_inc_ring_full(priv);
				return NETDEV_TX_BUSY;
			}
		}
	}

	for (seg = 0; seg < nr_segs; seg++) {
		unsigned int data_len = min(total_len, mss);
		unsigned int sidx = (prod + seg) & TXQ_MASK;
		struct p1023_tx_slot *slot = &q->slots[sidx];
		bool is_last = (seg == nr_segs - 1);
		struct qm_fd fd;
		dma_addr_t dma;
		unsigned int seg_len;

		seg_len = p1023_build_tso_seg(priv, q, skb, &tso, sidx,
					      hdr_len, data_len, is_last, l3r,
					      l3_off, l4_off, fd_cmd_base, &fd,
					      &dma);
		total_len -= data_len;

		local_irq_save(flags);
		np = this_cpu_ptr(priv->pcpu);
		if (unlikely(!p1023_eqcr_avail(np, 1))) {
			u32 rem_bytes;
			unsigned int k;

			local_irq_restore(flags);
			if (seg == 0) {
				dma_sync_single_range_for_cpu(priv->dev, dma, 0,
							      TX_OFFSET + seg_len,
							      DMA_TO_DEVICE);
				p1023_stop_txq_if_pending(priv, txq);
				return NETDEV_TX_BUSY;
			}

			/*
			 * Earlier segments are already in hardware: prepare the
			 * remaining FDs, then publish deferred state and stop
			 * txq under defer_lock so NAPI cannot wake txq early.
			 */
			slot->fd = fd;
			slot->skb = is_last ? skb : NULL;
			slot->zc_dma = 0;
			slot->len = seg_len;
			/* Publish slot metadata before deferred drain/confirm. */
			smp_store_release(&slot->in_use, 1);
			rem_bytes = seg_len;

			for (k = seg + 1; k < nr_segs; k++) {
				unsigned int ksidx = (prod + k) & TXQ_MASK;
				struct p1023_tx_slot *kslot = &q->slots[ksidx];
				bool klast = (k == nr_segs - 1);
				unsigned int kdata = min(total_len, mss);
				unsigned int klen;

				klen = p1023_build_tso_seg(priv, q, skb, &tso,
							   ksidx, hdr_len,
							   kdata, klast, l3r,
							   l3_off, l4_off,
							   fd_cmd_base,
							   &kslot->fd, &dma);
				total_len -= kdata;
				kslot->skb = klast ? skb : NULL;
				kslot->zc_dma = 0;
				kslot->len = klen;
				/* Publish slot metadata before deferred drain/confirm. */
				smp_store_release(&kslot->in_use, 1);
				rem_bytes += klen;
			}

			spin_lock_irqsave(&q->defer_lock, flags);
			netdev_tx_sent_queue(txq, rem_bytes);
			q->hw_prod = prod + seg;
			WRITE_ONCE(q->deferred, true);
			/* Publish deferred FDs before drain/confirm can run. */
			smp_store_release(&q->prod, prod + nr_segs);
			netif_tx_stop_queue(txq);
			np = this_cpu_ptr(priv->pcpu);
			np->tx_tso_deferred++;
			np->tx_tso_skbs++;
			spin_unlock_irqrestore(&q->defer_lock, flags);

			if (p1023_drain_deferred_txq(priv, qidx)) {
				schedule_delayed_work_on(
					cpumask_last(qman_affine_cpus()),
					&priv->tx_defer_work, 1);
			} else {
				/* Order deferred clear before cons check. */
				smp_mb();
				/* Pair with consumer release before reusing slots. */
				q->cons_cached = smp_load_acquire(&q->cons);
				if (prod + nr_segs - q->cons_cached <
				    TXQ_WAKE_THRESH)
					netif_tx_wake_queue(txq);
				else if (netif_tx_queue_stopped(txq))
					p1023_inc_ring_full(priv);
			}
			return NETDEV_TX_OK;
		}

		slot->skb = is_last ? skb : NULL;
		slot->zc_dma = 0;
		slot->len = seg_len;
		/* Publish slot metadata before hardware can confirm this FD. */
		smp_store_release(&slot->in_use, 1);
		netdev_tx_sent_queue(txq, seg_len);
		/* Publish slot and BQL before hardware can confirm this FD. */
		smp_store_release(&q->prod, prod + seg + 1);
		p1023_enqueue_commit(priv, np, &fd);
		if (is_last)
			np->tx_tso_skbs++;
		local_irq_restore(flags);
	}

	p1023_maybe_stop_txq(priv, txq, q, prod + nr_segs);
	return NETDEV_TX_OK;
}

static netdev_tx_t p1023_xmit(struct sk_buff *skb, struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	u16 qidx = skb_get_queue_mapping(skb);
	struct netdev_queue *txq = netdev_get_tx_queue(ndev, qidx);
	struct p1023_txq *q = &priv->txq[qidx];
	struct p1023_tx_slot *slot;
	struct p1023_napi *np;
	struct p1023_zc_tag *zc_tag = NULL;
	struct qm_fd fd = {};
	unsigned long flags;
	unsigned int sidx, len = skb->len, fd_off = TX_OFFSET;
	u32 prod;
	u8 *tx_buf;
	dma_addr_t dma = 0;
	bool zc = false;

	if (skb_is_gso(skb))
		return p1023_xmit_tso(skb, ndev, qidx, txq, q);

	if (unlikely(len > TX_STRIDE - TX_OFFSET))
		goto drop;

	if (unlikely(READ_ONCE(q->deferred))) {
		netif_tx_stop_queue(txq);
		/* Order queue stop before re-checking deferred flag. */
		smp_mb();
		if (!READ_ONCE(q->deferred)) {
			netif_tx_wake_queue(txq);
		} else {
			p1023_inc_ring_full(priv);
			return NETDEV_TX_BUSY;
		}
	}

	prod = q->prod;
	if (unlikely(prod - q->cons_cached >= TXQ_SLOTS)) {
		/* Refresh cached consumer index only when ring appears full. */
		q->cons_cached = smp_load_acquire(&q->cons);
		if (unlikely(prod - q->cons_cached >= TXQ_SLOTS)) {
			netif_tx_stop_queue(txq);
			/* Order queue stop before re-checking consumer progress. */
			smp_mb();
			/* Pair with consumer release before reusing completed slots. */
			q->cons_cached = smp_load_acquire(&q->cons);
			if (prod - q->cons_cached < TXQ_SLOTS) {
				netif_tx_wake_queue(txq);
			} else {
				p1023_inc_ring_full(priv);
				return NETDEV_TX_BUSY;
			}
		}
	}

	sidx = prod & TXQ_MASK;
	slot = &q->slots[sidx];
	/* Pair with completion release before overwriting this slot. */
	if (unlikely(smp_load_acquire(&slot->in_use))) {
		netif_tx_stop_queue(txq);
		/* Order queue stop before re-checking slot ownership. */
		smp_mb();
		/* Pair with completion release before overwriting this slot. */
		if (!smp_load_acquire(&slot->in_use)) {
			netif_tx_wake_queue(txq);
		} else {
			p1023_inc_ring_full(priv);
			return NETDEV_TX_BUSY;
		}
	}

	/* Zero-copy contiguous FD for uncloned linear SKBs with headroom. */
	if (likely(!skb_is_nonlinear(skb) && !skb_cloned(skb) &&
		   !skb_shared(skb) && skb_headroom(skb) >= 40)) {
		u8 *base = PTR_ALIGN_DOWN(skb->data - 40, 32);
		unsigned int off = skb->data - base;

		if (likely(base >= skb->head && off <= 511 &&
			   virt_addr_valid(base))) {
			struct p1023_zc_tag *tag =
				(struct p1023_zc_tag *)(base + 32);

			if (unlikely(p1023_tx_csum(skb,
						   (struct fman_prs_result *)base,
						   &fd)))
				goto drop;
			tag->magic = P1023_ZC_MAGIC;
			tag->qidx = qidx;
			tag->sidx = sidx;
			dma = dma_map_single(priv->dev, base, off + len,
					     DMA_TO_DEVICE);
			if (likely(!dma_mapping_error(priv->dev, dma) &&
				   dma == virt_to_phys(base) &&
				   !p1023_is_tx_bounce_dma(priv, dma))) {
				zc = true;
				zc_tag = tag;
				fd_off = off;
			} else {
				if (!dma_mapping_error(priv->dev, dma))
					dma_unmap_single(priv->dev, dma,
							 off + len,
							 DMA_TO_DEVICE);
				tag->magic = 0;
				memset(&fd, 0, sizeof(fd));
			}
		}
	}

	if (!zc) {
		tx_buf = q->tx_mem + (sidx << TX_STRIDE_SHIFT);
		dma = q->dma_base + (sidx << TX_STRIDE_SHIFT);

		/* Software gathering into contiguous FD avoids P1023 FMAN_A005. */
		if (unlikely(p1023_tx_csum(skb,
					   (struct fman_prs_result *)tx_buf,
					   &fd) ||
			     p1023_copy_skb(skb, tx_buf)))
			goto drop;
		dma_sync_single_range_for_device(priv->dev, dma, 0,
						 TX_OFFSET + len,
						 DMA_TO_DEVICE);
	}

	qm_fd_addr_set64(&fd, dma);
	qm_fd_set_contig(&fd, fd_off, len);
	fd.bpid = 0xff;
	fd.cmd |= cpu_to_be32(FM_FD_CMD_FCO | priv->fqs[TX_CONFIRM].fq.fqid);

	local_irq_save(flags);
	np = this_cpu_ptr(priv->pcpu);
	if (unlikely(!p1023_eqcr_avail(np, 1))) {
		local_irq_restore(flags);
		if (zc) {
			dma_unmap_single(priv->dev, dma, fd_off + len,
					 DMA_TO_DEVICE);
			zc_tag->magic = 0;
		} else {
			dma_sync_single_range_for_cpu(priv->dev, dma, 0,
						      TX_OFFSET + len,
						      DMA_TO_DEVICE);
		}
		p1023_stop_txq_if_pending(priv, txq);
		return NETDEV_TX_BUSY;
	}

	slot->skb = skb;
	slot->zc_dma = zc ? dma : 0;
	slot->len = len;
	slot->zc_len = zc ? fd_off + len : 0;
	/* Publish slot metadata before hardware can confirm this FD. */
	smp_store_release(&slot->in_use, 1);

	/* Account BQL and publish slot/prod BEFORE kicking QMan hardware. */
	netdev_tx_sent_queue(txq, len);
	prod++;
	/* Order slot metadata and BQL before hardware can confirm this FD. */
	smp_store_release(&q->prod, prod);
	p1023_enqueue_commit(priv, np, &fd);
	if (zc)
		np->tx_zc_pkts++;
	else
		np->tx_bounce_pkts++;
	local_irq_restore(flags);

	p1023_maybe_stop_txq(priv, txq, q, prod);
	return NETDEV_TX_OK;
drop:
	atomic_inc(&priv->tx_dropped);
	dev_kfree_skb_any(skb);
	return NETDEV_TX_OK;
}

static void p1023_adjust_link(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct phy_device *phy = ndev->phydev;

	iowrite32be(0, priv->dtsec0 + DTSEC_MACCFG1);
	if (phy->link && READ_ONCE(priv->running) && !priv->fault) {
		p1023_configure_dtsec_speed(priv, phy->speed, phy->duplex);
		iowrite32be(DTSEC_MACCFG1_RX_EN | DTSEC_MACCFG1_TX_EN,
			    priv->dtsec0 + DTSEC_MACCFG1);
		netif_carrier_on(ndev);
	} else {
		netif_carrier_off(ndev);
	}
	phy_print_status(phy);
}

static int p1023_activate_queues(struct p1023_priv *priv)
{
	struct bm_buffer buffers[8] = {};
	int i, j, ret;

	for (i = 0; i < FQ_COUNT; i++) {
		ret = qman_schedule_fq(&priv->fqs[i].fq);
		if (ret)
			goto fail;
	}
	for (i = 0; i < RX_COUNT; i += 8) {
		for (j = 0; j < 8; j++)
			bm_buffer_set64(&buffers[j], priv->rx[i + j].dma);
		ret = bman_release(priv->pool, buffers, 8);
		if (ret)
			goto fail;
	}
	priv->initialized = true;
	return 0;
fail:
	p1023_fault(priv, "DPAA queue/pool initialization failed");
	return ret;
}

static void p1023_set_rx_mode(struct net_device *ndev);

static int p1023_open(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	int ret;

	if (priv->fault)
		return -EIO;
	if (!priv->initialized) {
		ret = p1023_activate_queues(priv);
		if (ret)
			return ret;
	}
	p1023_program_mac_addr(priv, ndev->dev_addr);
	p1023_set_rx_mode(ndev);
	WRITE_ONCE(priv->running, true);
	iowrite32be(0x90000000, priv->bmi_tx0 + QMI_OFFSET);
	iowrite32be(PORT_ENABLE, priv->bmi_tx0);
	iowrite32be(PORT_ENABLE, priv->bmi_rx0);
	phy_start(ndev->phydev);
	netif_tx_start_all_queues(ndev);
	return 0;
}

static int p1023_stop(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct p1023_napi *np;
	int i, cpu;

	WRITE_ONCE(priv->running, false);
	netif_tx_disable(ndev);
	cancel_delayed_work_sync(&priv->tx_defer_work);
	phy_stop(ndev->phydev);
	netif_carrier_off(ndev);
	iowrite32be(DTSEC_MACCFG1_TX_EN, priv->dtsec0 + DTSEC_MACCFG1);
	if (p1023_stop_port(priv->bmi_rx0, false))
		p1023_fault(priv, "RX stop timed out");
	/* NAPI stays alive to receive the last TX confirmation and drain RX. */
	for (i = 0; i < 50 && p1023_tx_pending(priv); i++) {
		p1023_drain_deferred_tx(priv);
		msleep(20);
	}
	if (p1023_tx_pending(priv))
		p1023_fault(priv, "TX completion timed out");
	if (p1023_stop_port(priv->bmi_tx0, true))
		p1023_fault(priv, "TX stop timed out");
	iowrite32be(0x10000000, priv->bmi_tx0 + QMI_OFFSET);
	iowrite32be(0x10000000, priv->bmi_rx0 + QMI_OFFSET);
	iowrite32be(0, priv->dtsec0 + DTSEC_MACCFG1);
	for_each_cpu(cpu, qman_affine_cpus()) {
		np = per_cpu_ptr(priv->pcpu, cpu);
		napi_synchronize(&np->napi);
	}
	if (!p1023_tx_pending(priv)) {
		for (i = 0; i < TXQ_COUNT; i++)
			netdev_tx_reset_queue(netdev_get_tx_queue(ndev, i));
	}
	return 0;
}

static int p1023_set_mac(struct net_device *ndev, void *addr)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	int ret = eth_mac_addr(ndev, addr);

	if (!ret)
		p1023_program_mac_addr(priv, ndev->dev_addr);
	return ret;
}

static void p1023_set_rx_mode(struct net_device *ndev)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	u32 mode = ioread32be(priv->dtsec0 + DTSEC_RCTRL) & ~DTSEC_RCTRL_PROM;

	if ((ndev->flags & IFF_PROMISC) || !netdev_uc_empty(ndev))
		mode |= DTSEC_RCTRL_UPROM;
	if ((ndev->flags & (IFF_PROMISC | IFF_ALLMULTI)) ||
	    !netdev_mc_empty(ndev))
		mode |= DTSEC_RCTRL_MPROM;
	iowrite32be(mode, priv->dtsec0 + DTSEC_RCTRL);
}

/* Keep hardware counters separate: some discard causes may overlap. */
static const char p1023_stat_names[][ETH_GSTRING_LEN] = {
	"rx_bmi_discard",   "rx_bmi_no_buffer", "rx_mac_crc",
	"rx_mac_alignment", "rx_mac_drop",	"tx_ring_busy",
};

static void p1023_get_strings(struct net_device *ndev, u32 set, u8 *data)
{
	if (set == ETH_SS_STATS)
		memcpy(data, p1023_stat_names, sizeof(p1023_stat_names));
}

static int p1023_get_sset_count(struct net_device *ndev, int set)
{
	return set == ETH_SS_STATS ? ARRAY_SIZE(p1023_stat_names) : -EOPNOTSUPP;
}

static void p1023_get_ethtool_stats(struct net_device *ndev,
				    struct ethtool_stats *stats, u64 *data)
{
	struct p1023_priv *priv = netdev_priv(ndev);

	data[0] = ioread32be(priv->bmi_rx0 + 0x214);
	data[1] = ioread32be(priv->bmi_rx0 + 0x21c);
	data[2] = ioread32be(priv->dtsec0 + 0x224);
	data[3] = ioread32be(priv->dtsec0 + 0x23c);
	data[4] = ioread32be(priv->dtsec0 + 0x25c);
	data[5] = p1023_tx_busy_count(priv);
}

static int p1023_get_coalesce(struct net_device *ndev,
			      struct ethtool_coalesce *c,
			      struct kernel_ethtool_coalesce *kernel_coal,
			      struct netlink_ext_ack *extack)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct qman_portal *rx_p =
		qman_get_affine_portal(cpumask_first(qman_affine_cpus()));
	struct qman_portal *tx_p =
		qman_get_affine_portal(cpumask_last(qman_affine_cpus()));
	u32 period = 0;
	u8 thresh = 0;

	if (rx_p) {
		if (priv->qman_clk_hz) {
			qman_portal_get_iperiod(rx_p, &period);
			c->rx_coalesce_usecs =
				p1023_itpr_to_usecs(priv, period);
		}
		qman_dqrr_get_ithresh(rx_p, &thresh);
		c->rx_max_coalesced_frames = thresh;
	}
	if (tx_p) {
		if (priv->qman_clk_hz) {
			qman_portal_get_iperiod(tx_p, &period);
			c->tx_coalesce_usecs =
				p1023_itpr_to_usecs(priv, period);
		}
		qman_dqrr_get_ithresh(tx_p, &thresh);
		c->tx_max_coalesced_frames = thresh;
	}
	return 0;
}

static int p1023_set_coalesce(struct net_device *ndev,
			      struct ethtool_coalesce *c,
			      struct kernel_ethtool_coalesce *kernel_coal,
			      struct netlink_ext_ack *extack)
{
	struct p1023_priv *priv = netdev_priv(ndev);
	struct qman_portal *rx_p =
		qman_get_affine_portal(cpumask_first(qman_affine_cpus()));
	struct qman_portal *tx_p =
		qman_get_affine_portal(cpumask_last(qman_affine_cpus()));
	u32 rx_ticks = 0, tx_ticks = 0;
	int ret;

	/* Validate both portals before changing either one. */
	if (c->rx_max_coalesced_frames > 15 || c->tx_max_coalesced_frames > 15)
		return -EINVAL;
	if (priv->qman_clk_hz) {
		ret = p1023_usecs_to_itpr(priv, c->rx_coalesce_usecs,
					  &rx_ticks);
		if (ret)
			return ret;
		ret = p1023_usecs_to_itpr(priv, c->tx_coalesce_usecs,
					  &tx_ticks);
		if (ret)
			return ret;
	} else if (c->rx_coalesce_usecs || c->tx_coalesce_usecs) {
		return -EOPNOTSUPP;
	}
	if (tx_p == rx_p &&
	    ((priv->qman_clk_hz && rx_ticks != tx_ticks) ||
	     c->rx_max_coalesced_frames != c->tx_max_coalesced_frames))
		return -EINVAL;
	if (rx_p) {
		if (priv->qman_clk_hz) {
			ret = qman_portal_set_iperiod(rx_p, rx_ticks);
			if (ret)
				return ret;
		}
		ret = qman_dqrr_set_ithresh(rx_p, c->rx_max_coalesced_frames);
		if (ret)
			return ret;
	}
	if (tx_p && tx_p != rx_p) {
		if (priv->qman_clk_hz) {
			ret = qman_portal_set_iperiod(tx_p, tx_ticks);
			if (ret)
				return ret;
		}
		ret = qman_dqrr_set_ithresh(tx_p, c->tx_max_coalesced_frames);
		if (ret)
			return ret;
	}
	return 0;
}

static void p1023_stats(struct net_device *ndev, struct rtnl_link_stats64 *stats)
{
	struct p1023_priv *priv = netdev_priv(ndev);

	dev_get_tstats64(ndev, stats);
	stats->rx_errors = atomic_read(&priv->rx_errors);
	stats->tx_errors = atomic_read(&priv->tx_errors);
	stats->rx_dropped = atomic_read(&priv->rx_dropped);
	stats->tx_dropped = atomic_read(&priv->tx_dropped);
}

static void p1023_tx_timeout(struct net_device *ndev, unsigned int txqueue)
{
	p1023_fault(netdev_priv(ndev), "TX timeout");
}

static const struct net_device_ops p1023_netdev_ops = {
	.ndo_open = p1023_open,
	.ndo_stop = p1023_stop,
	.ndo_start_xmit = p1023_xmit,
	.ndo_features_check = p1023_features_check,
	.ndo_tx_timeout = p1023_tx_timeout,
	.ndo_set_mac_address = p1023_set_mac,
	.ndo_set_rx_mode = p1023_set_rx_mode,
	.ndo_validate_addr = eth_validate_addr,
	.ndo_get_stats64 = p1023_stats,
};

static const struct ethtool_ops p1023_ethtool_ops = {
	.supported_coalesce_params = ETHTOOL_COALESCE_RX_USECS |
				     ETHTOOL_COALESCE_RX_MAX_FRAMES |
				     ETHTOOL_COALESCE_TX_USECS |
				     ETHTOOL_COALESCE_TX_MAX_FRAMES,
	.get_link = ethtool_op_get_link,
	.get_strings = p1023_get_strings,
	.get_sset_count = p1023_get_sset_count,
	.get_ethtool_stats = p1023_get_ethtool_stats,
	.get_coalesce = p1023_get_coalesce,
	.set_coalesce = p1023_set_coalesce,
	.get_link_ksettings = phy_ethtool_get_link_ksettings,
	.set_link_ksettings = phy_ethtool_set_link_ksettings,
};

static const struct ethtool_ops p1023_ethtool_ops_no_timer = {
	.supported_coalesce_params = ETHTOOL_COALESCE_RX_MAX_FRAMES |
				     ETHTOOL_COALESCE_TX_MAX_FRAMES,
	.get_link = ethtool_op_get_link,
	.get_strings = p1023_get_strings,
	.get_sset_count = p1023_get_sset_count,
	.get_ethtool_stats = p1023_get_ethtool_stats,
	.get_coalesce = p1023_get_coalesce,
	.set_coalesce = p1023_set_coalesce,
	.get_link_ksettings = phy_ethtool_get_link_ksettings,
	.set_link_ksettings = phy_ethtool_set_link_ksettings,
};

static int p1023_regs_show(struct seq_file *m, void *v)
{
	struct p1023_priv *priv = m->private;
	struct qm_mcr_queryfq_np state;
	struct p1023_napi *np;
	void __iomem *ci;
	int cpu, i, ret;

	seq_printf(
		m,
		"mode=dpaa running=%d fault=%d pool=%d tx_pending=%u tx_ring_busy=%u\n",
		READ_ONCE(priv->running), READ_ONCE(priv->fault),
		bman_get_bpid(priv->pool), p1023_tx_pending(priv),
		p1023_tx_busy_count(priv));
	{
		u32 zc = 0, bounce = 0, tso = 0;

		for_each_cpu(cpu, qman_affine_cpus()) {
			np = per_cpu_ptr(priv->pcpu, cpu);
			zc += READ_ONCE(np->tx_zc_pkts);
			bounce += READ_ONCE(np->tx_bounce_pkts);
			tso += READ_ONCE(np->tx_tso_skbs);
		}
		seq_printf(m,
			   "tx_backpressure eqcr_busy=%u ring_full=%u tso_deferred=%u zc=%u bounce=%u tso=%u\n",
			   p1023_tx_eqcr_busy_count(priv),
			   p1023_tx_ring_full_count(priv),
			   p1023_tx_tso_deferred_count(priv),
			   zc, bounce, tso);
	}
	seq_printf(m, "svr=%08x ucode=%u.%u.%u tx_format=contig\n", priv->svr,
		   priv->ucode_version >> 16, (priv->ucode_version >> 8) & 255,
		   priv->ucode_version & 255);
	seq_printf(m, "rx cfg=%08x status=%08x nia=%08x fq=%u error_fq=%u\n",
		   ioread32be(priv->bmi_rx0), ioread32be(priv->bmi_rx0 + 4),
		   ioread32be(priv->bmi_rx0 + 0x20),
		   priv->fqs[RX_DEFAULT].fq.fqid, priv->fqs[RX_ERROR].fq.fqid);
	seq_printf(
		m,
		"tx cfg=%08x status=%08x nia=%08x fq=%u confirm_fq=%u error_fq=%u\n",
		ioread32be(priv->bmi_tx0), ioread32be(priv->bmi_tx0 + 4),
		ioread32be(priv->bmi_tx0 + 0x18), priv->fqs[TX_QUEUE].fq.fqid,
		priv->fqs[TX_CONFIRM].fq.fqid, priv->fqs[TX_ERROR].fq.fqid);
	seq_printf(m, "qman_error=%08x bman_error=%08x bman_fbpr_fpc=%08x\n",
		   ioread32be(priv->qbman + 0xe00),
		   ioread32be(priv->qbman + 0x2e00),
		   ioread32be(priv->qbman + 0x2800));
	for (i = 0; i < FQ_COUNT; i++) {
		ret = qman_query_fq_np(&priv->fqs[i].fq, &state);
		if (ret)
			seq_printf(m, "fq=%u query_error=%d\n",
				   priv->fqs[i].fq.fqid, ret);
		else
			seq_printf(m, "fq=%u state=%02x frames=%u\n",
				   priv->fqs[i].fq.fqid, state.state,
				   qm_mcr_np_get(&state, frm_cnt));
	}
	for_each_cpu(cpu, qman_affine_cpus()) {
		np = per_cpu_ptr(priv->pcpu, cpu);
		seq_printf(m,
			   "portal_cpu=%d napi_polls=%u frames=%u rx_csum=%u\n",
			   cpu, READ_ONCE(np->polls), READ_ONCE(np->frames),
			   READ_ONCE(np->rx_csum));
		ci = priv->bman_ci + cpu * 0x1000;
		seq_printf(
			m,
			"bman_cpu=%d rcr_pi=%08x rcr_ci=%08x isr=%08x ier=%08x\n",
			cpu, ioread32be(ci), ioread32be(ci + 4),
			ioread32be(ci + 0xe00), ioread32be(ci + 0xe04));
	}
	return 0;
}

static int p1023_map_portals(struct p1023_priv *priv)
{
	struct device_node *node;
	struct resource ce, ci;
	struct p1023_napi *np;
	u32 cpu;
	int ret, i;

	for_each_compatible_node(node, NULL, "fsl,qman-portal") {
		if (of_property_read_u32(node, "cell-index", &cpu) ||
		    !cpumask_test_cpu(cpu, qman_affine_cpus()))
			continue;
		np = per_cpu_ptr(priv->pcpu, cpu);
		ret = of_address_to_resource(node, 0, &ce);
		if (!ret)
			ret = of_address_to_resource(node, 1, &ci);
		if (ret)
			goto fail;
		np->eqcr = devm_memremap(priv->dev, ce.start,
					 resource_size(&ce), MEMREMAP_WB);
		if (IS_ERR(np->eqcr)) {
			ret = PTR_ERR(np->eqcr);
			goto fail;
		}
		np->qman_ci =
			devm_ioremap(priv->dev, ci.start, resource_size(&ci));
		if (!np->qman_ci) {
			ret = -ENOMEM;
			goto fail;
		}
		np->eqcr_pi = ioread32be(np->qman_ci) & 15;
		if ((np->eqcr_pi & 7) != (ioread32be(np->qman_ci + 4) & 7)) {
			ret = -EBUSY;
			goto fail;
		}
		np->eqcr_avail = 7;
		for (i = 0; i < 8; i++) {
			unsigned long tail = (unsigned long)np->eqcr + i * 64 + 32;

			memset((void *)tail, 0, 32);
			flush_dcache_range(tail, tail + 32);
		}
	}
	for_each_cpu(cpu, qman_affine_cpus())
		if (!per_cpu_ptr(priv->pcpu, cpu)->qman_ci)
			return -ENODEV;
	return 0;
fail:
	of_node_put(node);
	return ret;
}

static int p1023_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *phy_np, *mdio_np, *soc_np;
	struct mii_bus *mdio_bus;
	struct resource resource;
	u32 portal_base;
	struct net_device *ndev;
	struct p1023_priv *priv;
	struct p1023_napi *np;
	u8 mac[ETH_ALEN];
	u32 a1, a2;
	int cpu, i, ret;

	if (!dev->of_node)
		return -ENODEV;
	if (!qman_portals_probed() || !bman_portals_probed())
		return -EPROBE_DEFER;
	/* Linux's EQCR software state must have no other producer. */
	if (IS_ENABLED(CONFIG_FSL_DPAA_ETH) || IS_ENABLED(CONFIG_FSL_QMAN_TEST))
		return -EBUSY;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	ndev = alloc_etherdev_mqs(sizeof(*priv), TXQ_COUNT, 1);
	if (!ndev)
		return -ENOMEM;
	SET_NETDEV_DEV(ndev, dev);
	priv = netdev_priv(ndev);
	priv->ndev = ndev;
	priv->dev = dev;
	soc_np = of_find_node_by_type(NULL, "soc");
	if (soc_np) {
		u32 bus_freq = 0;

		if (of_property_read_u32(soc_np, "bus-frequency", &bus_freq) ||
		    !bus_freq)
			of_property_read_u32(soc_np, "clock-frequency",
					     &bus_freq);
		priv->qman_clk_hz = bus_freq;
		of_node_put(soc_np);
	}
	if (!priv->qman_clk_hz)
		dev_warn(dev,
			 "SoC clock unknown; timer coalescing controls unavailable\n");
	INIT_DELAYED_WORK(&priv->recovery, p1023_recover);
	INIT_DELAYED_WORK(&priv->tx_defer_work, p1023_tx_defer_work_fn);
	for (i = 0; i < TXQ_COUNT; i++)
		spin_lock_init(&priv->txq[i].defer_lock);
	ndev->priv_flags &= ~IFF_TX_SKB_SHARING;
	hash_init(priv->rx_hash);
	priv->svr = mfspr(SPRN_SVR);
	ret = of_address_to_resource(dev->of_node, 0, &resource);
	if (ret)
		goto free_netdev;
	if (!devm_request_mem_region(dev, resource.start, FM_MDIO0_OFF,
				     DRV_NAME)) {
		ret = -EBUSY;
		goto free_netdev;
	}
	priv->fman =
		devm_ioremap(dev, resource.start, resource_size(&resource));
	if (of_property_read_u32(dev->of_node->parent, "cisco,portal-base",
				 &portal_base)) {
		ret = -EINVAL;
		goto free_netdev;
	}
	priv->qbman = devm_ioremap(dev, 0xe0088000, 0x3000);
	priv->bman_ci = devm_ioremap(dev, portal_base + 0x300000, 0x2000);
	if (!priv->fman || !priv->qbman || !priv->bman_ci) {
		ret = -ENOMEM;
		goto free_netdev;
	}
	priv->muram = priv->fman + FM_MURAM_OFF;
	priv->bmi_rx0 = priv->fman + FM_BMI_RX0_OFF;
	priv->bmi_tx0 = priv->fman + FM_BMI_TX0_OFF;
	priv->dtsec0 = priv->fman + FM_DTSEC0_OFF;
	a1 = ioread32be(priv->dtsec0 + DTSEC_MACSTNADDR1);
	a2 = ioread32be(priv->dtsec0 + DTSEC_MACSTNADDR2);
	mac[0] = a2 >> 16;
	mac[1] = a2 >> 24;
	mac[2] = a1;
	mac[3] = a1 >> 8;
	mac[4] = a1 >> 16;
	mac[5] = a1 >> 24;
	if (is_valid_ether_addr(mac)) {
		eth_hw_addr_set(ndev, mac);
	} else {
		/* ap-hardware assigns the EEPROM MAC before netifd starts. */
		eth_hw_addr_random(ndev);
		dev_info(
			dev,
			"no ROMMON MAC; waiting for EEPROM identity service\n");
	}
	iowrite32be(0, priv->dtsec0 + DTSEC_MACCFG1);
	ret = p1023_stop_port(priv->bmi_rx0, false);
	if (!ret)
		ret = p1023_stop_port(priv->bmi_tx0, true);
	if (!ret) {
		phy_np = of_parse_phandle(dev->of_node, "phy-handle", 0);
		mdio_np = of_get_parent(phy_np);
		of_node_put(phy_np);
		mdio_bus = of_mdio_find_bus(mdio_np);
		of_node_put(mdio_np);
		if (!mdio_bus) {
			ret = -EPROBE_DEFER;
			goto free_netdev;
		}
		mutex_lock(&mdio_bus->mdio_lock);
		ret = p1023_fman_hw_init(priv, ndev->dev_addr);
		mutex_unlock(&mdio_bus->mdio_lock);
		put_device(&mdio_bus->dev);
	}
	if (ret)
		goto free_netdev;
	ndev->tstats = netdev_alloc_pcpu_stats(struct pcpu_sw_netstats);
	priv->pcpu = alloc_percpu(struct p1023_napi);
	if (!ndev->tstats || !priv->pcpu) {
		ret = -ENOMEM;
		goto free_pcpu;
	}
	ret = p1023_map_portals(priv);
	if (ret)
		goto free_pcpu;
	ret = p1023_alloc_buffers(priv);
	if (ret)
		goto free_pcpu;
	priv->pool = bman_new_pool();
	if (!priv->pool) {
		ret = -ENOMEM;
		goto free_buffers;
	}
	ret = p1023_create_fqs(priv);
	if (ret)
		goto free_pool;
	ret = p1023_init_parser(priv);
	if (ret)
		goto free_fqs;
	p1023_init_ports(priv);
	phy_np = of_parse_phandle(dev->of_node, "phy-handle", 0);
	if (!phy_np) {
		ret = -ENODEV;
		goto free_fqs;
	}
	if (!of_phy_connect(ndev, phy_np, p1023_adjust_link, 0,
			    PHY_INTERFACE_MODE_RGMII_ID)) {
		of_node_put(phy_np);
		ret = -EPROBE_DEFER;
		goto free_fqs;
	}
	of_node_put(phy_np);
	ndev->netdev_ops = &p1023_netdev_ops;
	ndev->ethtool_ops = priv->qman_clk_hz ? &p1023_ethtool_ops :
						&p1023_ethtool_ops_no_timer;
	ndev->min_mtu = ETH_MIN_MTU;
	ndev->max_mtu = 1500;
	ndev->needed_headroom = TX_ZC_HEADROOM;
	ndev->hw_features = NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM |
			    NETIF_F_RXCSUM | NETIF_F_TSO | NETIF_F_TSO6;
	/* SG/TSO describe accepted SKB layout; FMan always sees contig FDs. */
	ndev->features |= ndev->hw_features | NETIF_F_SG;
	ndev->vlan_features = NETIF_F_SG;
	ndev->hw_enc_features = NETIF_F_SG;
	ndev->gso_max_segs = TX_GSO_MAX_SEGS;
	ndev->gso_max_size = GSO_MAX_SIZE;
#ifdef CONFIG_BQL
	for (i = 0; i < TXQ_COUNT; i++)
		netdev_get_tx_queue(ndev, i)->dql.min_limit = 32768;
#endif
	for_each_cpu(cpu, qman_affine_cpus()) {
		np = per_cpu_ptr(priv->pcpu, cpu);
		np->priv = priv;
		np->portal = qman_get_affine_portal(cpu);
		netif_napi_add(ndev, &np->napi, p1023_poll, NAPI_POLL_WEIGHT);
		napi_enable(&np->napi);
	}
	ret = register_netdev(ndev);
	if (ret)
		goto del_napi;
	platform_set_drvdata(pdev, ndev);
	if (!proc_create_single_data("p1023_fman_regs", 0444, NULL,
				     p1023_regs_show, priv))
		netdev_warn(ndev, "register diagnostics unavailable\n");
	netdev_info(
		ndev,
		"DPAA: BMan pool %d, RX/TX confirmations via QMan IRQ/NAPI\n",
		bman_get_bpid(priv->pool));
	return 0;
del_napi:
	for_each_cpu(cpu, qman_affine_cpus()) {
		np = per_cpu_ptr(priv->pcpu, cpu);
		napi_disable(&np->napi);
		netif_napi_del(&np->napi);
	}
	phy_disconnect(ndev->phydev);
free_fqs:
	for (i = 0; i < FQ_COUNT; i++)
		qman_destroy_fq(&priv->fqs[i].fq);
free_pool:
	bman_free_pool(priv->pool);
free_buffers:
	p1023_free_buffers(priv);
free_pcpu:
	free_percpu(priv->pcpu);
	free_percpu(ndev->tstats);
free_netdev:
	free_netdev(ndev);
	return ret;
}

static const struct of_device_id p1023_of_match[] = {
	{ .compatible = "cisco,p1023-fman-dpaa" },
	{}
};
MODULE_DEVICE_TABLE(of, p1023_of_match);

static struct platform_driver p1023_driver = {
	.probe = p1023_probe,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = p1023_of_match,
		/* Hardware-owned DMA/QMan queues remain active until reboot. */
		.suppress_bind_attrs = true,
	},
};

static int __init p1023_init(void)
{
	return platform_driver_register(&p1023_driver);
}

module_init(p1023_init);
MODULE_DESCRIPTION("Cisco AP3G2 P1023 FMan DPAA Ethernet driver");
MODULE_LICENSE("GPL");
