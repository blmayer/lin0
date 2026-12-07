// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2020, The Linux Foundation. All rights reserved.
 */

#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/dmaengine.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mutex.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/fs.h>
#include <linux/gfp.h>
#include <linux/mm.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

#include "ipa_gsi.h"
#include "ipa.h"
#include "ipa_dma.h"
#include "ipa_dma_private.h"
#include "ipa_gsi.h"
#include "ipa_trans.h"
#include "ipa_data.h"
#include "ipa_modem.h"

static void bam_rx_free(void);
static int bam_arm_rx_pipe(struct ipa_dma *bam, u32 channel_id);
void ipa_mark(const char *msg);

/* How many RX buffers per open to hex-dump to the kernel log. */
static unsigned int bam_rx_log = 4;
module_param_named(rx_log, bam_rx_log, uint, 0644);
MODULE_PARM_DESC(rx_log, "RX buffers to hex-dump per open");

void ipa_mark_routes_dev(struct net_device *netdev);

/**
 * DOC: The IPA Smart Peripheral System Interface
 *
 * The Smart Peripheral System is a means to communicate over BAM pipes to
 * the IPA block. The Modem also uses BAM pipes to communicate with the IPA
 * core.
 *
 * Refer the GSI documentation, because BAM is a precursor to GSI and more or less
 * the same, conceptually (maybe, IDK, I have no docs to go through).
 *
 * Each channel here corresponds to 1 BAM pipe configured in BAM2BAM mode
 *
 * IPA cmds are transferred one at a time, each in one BAM transfer.
 */

/* Get and configure the BAM DMA channel */
int bam_channel_init_one(struct ipa_dma *bam,
			 const struct ipa_gsi_endpoint_data *data, bool command)
{
	struct dma_slave_config bam_config;
	u32 channel_id = data->channel_id;
	struct ipa_channel *channel = &bam->channel[channel_id];
	int ret;

	/*TODO: if (!bam_channel_data_valid(bam, data))
		return -EINVAL;*/

	channel->dma_subsys = bam;
	channel->dma_chan = dma_request_chan(bam->dev, data->channel_name);
	channel->toward_ipa = data->toward_ipa;
	channel->command = command;
	channel->tlv_count = data->channel.tlv_count;
	channel->tre_count = data->channel.tre_count;
	if (IS_ERR(channel->dma_chan)) {
		dev_err(bam->dev, "failed to request BAM channel %s: %d\n",
				data->channel_name,
				(int) PTR_ERR(channel->dma_chan));
		return PTR_ERR(channel->dma_chan);
	}

	ret = ipa_channel_trans_init(bam, data->channel_id);
	if (ret)
		goto err_dma_chan_free;

	if (data->toward_ipa) {
		bam_config.direction = DMA_MEM_TO_DEV;
		bam_config.dst_maxburst = channel->tlv_count;
	} else {
		bam_config.direction = DMA_DEV_TO_MEM;
		bam_config.src_maxburst = channel->tlv_count;
	}

	dmaengine_slave_config(channel->dma_chan, &bam_config);

	if (command)
		ret = ipa_cmd_pool_init(channel, 256);

	if (!ret)
		return 0;

err_dma_chan_free:
	dma_release_channel(channel->dma_chan);
	return ret;
}

static void bam_channel_exit_one(struct ipa_channel *channel)
{
	if (channel->dma_chan) {
		dmaengine_terminate_sync(channel->dma_chan);
		dma_release_channel(channel->dma_chan);
	}
}

/* Get channels from BAM_DMA */
int bam_channel_init(struct ipa_dma *bam, u32 count,
		const struct ipa_gsi_endpoint_data *data)
{

	int ret = 0;
	u32 i;

	for (i = 0; i < count; ++i) {
		bool command = i == IPA_ENDPOINT_AP_COMMAND_TX;

		if (!data[i].channel_name || data[i].ee_id == GSI_EE_MODEM)
			continue;

		ret = bam_channel_init_one(bam, &data[i], command);
		if (ret)
			goto err_unwind;
	}

	return ret;

err_unwind:
	while (i--) {
		if (ipa_gsi_endpoint_data_empty(&data[i]))
			continue;

		bam_channel_exit_one(&bam->channel[i]);
	}
	return ret;
}

/* Inverse of bam_channel_init() */
void bam_channel_exit(struct ipa_dma *bam)
{
	u32 channel_id = BAM_CHANNEL_COUNT_MAX - 1;

	do
		bam_channel_exit_one(&bam->channel[channel_id]);
	while (channel_id--);
}

/* Inverse of bam_init() */
static void bam_exit(struct ipa_dma *bam)
{
	bam_rx_free();
	mutex_destroy(&bam->mutex);
	bam_channel_exit(bam);
}

/* Return the channel id associated with a given channel */
static u32 bam_channel_id(struct ipa_channel *channel)
{
	return channel - &channel->dma_subsys->channel[0];
}

static void
bam_channel_tx_update(struct ipa_channel *channel, struct ipa_trans *trans)
{
	u64 byte_count = trans->byte_count + trans->len;
	u64 trans_count = trans->trans_count + 1;

	byte_count -= channel->compl_byte_count;
	channel->compl_byte_count += byte_count;
	trans_count -= channel->compl_trans_count;
	channel->compl_trans_count += trans_count;

	ipa_gsi_channel_tx_completed(channel->dma_subsys, bam_channel_id(channel),
					   trans_count, byte_count);
}

static void
bam_channel_rx_update(struct ipa_channel *channel, struct ipa_trans *trans)
{
	/* FIXME */
	u64 byte_count = trans->byte_count + trans->len;

	channel->byte_count += byte_count;
	channel->trans_count++;
}

/* Consult hardware, move any newly completed transactions to completed list */
static void bam_channel_update(struct ipa_channel *channel)
{
	struct ipa_trans *trans;
	struct ipa_trans *done = NULL;

	/* Completions are in order.  Stop at the first one still pending.
	 * An empty list, or a list with nothing complete, is not an event.
	 */
	list_for_each_entry(trans, &channel->trans_info.pending, links) {
		enum dma_status trans_status =
				dma_async_is_tx_complete(channel->dma_chan,
					trans->cookie, NULL, NULL);
		if (trans_status != DMA_COMPLETE)
			break;
		done = trans;
	}
	if (!done)
		return;

	trans = done;
	/* Get the transaction for the latest completed event.  Take a
	 * reference to keep it from completing before we give the events
	 * for this and previous transactions back to the hardware.
	 */
	refcount_inc(&trans->refcount);

	/* For RX channels, update each completed transaction with the number
	 * of bytes that were actually received.  For TX channels, report
	 * the number of transactions and bytes this completion represents
	 * up the network stack.
	 */
	if (channel->toward_ipa)
		bam_channel_tx_update(channel, trans);
	else
		bam_channel_rx_update(channel, trans);

	ipa_trans_move_complete(trans);

	ipa_trans_free(trans);
}

/**
 * bam_channel_poll_one() - Return a single completed transaction on a channel
 * @channel:	Channel to be polled
 *
 * Return:	Transaction pointer, or null if none are available
 *
 * This function returns the first entry on a channel's completed transaction
 * list.  If that list is empty, the hardware is consulted to determine
 * whether any new transactions have completed.  If so, they're moved to the
 * completed list and the new first entry is returned.  If there are no more
 * completed transactions, a null pointer is returned.
 */
static struct ipa_trans *bam_channel_poll_one(struct ipa_channel *channel)
{
	struct ipa_trans *trans;

	/* Get the first transaction from the completed list */
	trans = ipa_channel_trans_complete(channel);
	if (!trans) {
		bam_channel_update(channel);
		trans = ipa_channel_trans_complete(channel);
	}

	if (trans)
		ipa_trans_move_polled(trans);

	return trans;
}

/**
 * bam_channel_poll() - NAPI poll function for a channel
 * @napi:	NAPI structure for the channel
 * @budget:	Budget supplied by NAPI core
 *
 * Return:	Number of items polled (<= budget)
 *
 * Single transactions completed by hardware are polled until either
 * the budget is exhausted, or there are no more.  Each transaction
 * polled is passed to ipa_trans_complete(), to perform remaining
 * completion processing and retire/free the transaction.
 */
static int bam_channel_poll(struct napi_struct *napi, int budget)
{
	struct ipa_channel *channel;
	int count = 0;

	channel = container_of(napi, struct ipa_channel, napi);
	while (count < budget) {
		struct ipa_trans *trans;

		count++;
		trans = bam_channel_poll_one(channel);
		if (!trans)
			break;
		ipa_trans_complete(trans);
	}

	if (count < budget)
		napi_complete(&channel->napi);

	return count;
}

/* Setup function for a single channel */
static void bam_channel_setup_one(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	if (!channel->dma_subsys)
		return;	/* Ignore uninitialized channels */

	if (channel->toward_ipa) {
		netif_napi_add_tx(bam->dummy_dev, &channel->napi,
				  bam_channel_poll);
	} else {
		netif_napi_add(bam->dummy_dev, &channel->napi,
			       bam_channel_poll);
	}
	napi_enable(&channel->napi);
}

static void bam_channel_teardown_one(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	if (!channel->dma_subsys)
		return;		/* Ignore uninitialized channels */

	netif_napi_del(&channel->napi);
}

/* Setup function for channels */
static int bam_channel_setup(struct ipa_dma *bam)
{
	u32 channel_id = 0;
	int ret;

	mutex_lock(&bam->mutex);

	do
		bam_channel_setup_one(bam, channel_id);
	while (++channel_id < BAM_CHANNEL_COUNT_MAX);

	/* Make sure no channels were defined that hardware does not support */
	while (channel_id < BAM_CHANNEL_COUNT_MAX) {
		struct ipa_channel *channel = &bam->channel[channel_id++];

		if (!channel->dma_subsys)
			continue;	/* Ignore uninitialized channels */

		dev_err(bam->dev, "channel %u not supported by hardware\n",
			channel_id - 1);
		channel_id = BAM_CHANNEL_COUNT_MAX;
		goto err_unwind;
	}

	mutex_unlock(&bam->mutex);

	return 0;

err_unwind:
	while (channel_id--)
		bam_channel_teardown_one(bam, channel_id);

	mutex_unlock(&bam->mutex);

	return ret;
}

/* Inverse of bam_channel_setup() */
static void bam_channel_teardown(struct ipa_dma *bam)
{
	u32 channel_id;

	mutex_lock(&bam->mutex);

	channel_id = BAM_CHANNEL_COUNT_MAX;
	do
		bam_channel_teardown_one(bam, channel_id);
	while (channel_id--);

	mutex_unlock(&bam->mutex);
}


/* Program a data pipe while the modem is still down.
 *
 * The generic BAM DMA engine resets a pipe the first time it is used.
 * This BAM is owned by the modem: that reset after the modem has booted
 * takes the whole chip down. A data descriptor is the DMA address, the
 * real length, and end-of-transfer, with no command flag. Issuing one
 * empty transfer here performs the pipe setup. Later packets reuse the
 * pipe and do not reset it.
 */
static void ipa_note(const char *msg);

/* Same layout as the block above bam_arm_tx_pipe(). Defined here so the
 * RX prime can borrow the TX fifo, which is memory the BAM already uses.
 */
struct ipa_virt_dma_chan {
	struct dma_chan chan;
	struct tasklet_struct task;
	void (*desc_free)(void *);
	spinlock_t lock;
	struct list_head desc_allocated;
	struct list_head desc_submitted;
	struct list_head desc_issued;
	struct list_head desc_completed;
	struct list_head desc_terminated;
	void *cyclic;
};

struct ipa_bam_chan_view {
	struct ipa_virt_dma_chan vc;
	void *bdev;
	u32 id;
	struct dma_slave_config slave;
	struct ipa_bam_desc *fifo_virt;
	dma_addr_t fifo_phys;
};

int bam_prime_channel(struct ipa_dma *bam, u32 channel_id)
{
	return bam_arm_rx_pipe(bam, channel_id);
}

static int bam_setup(struct ipa_dma *bam)
{
	return bam_channel_setup(bam);
}

static void bam_teardown(struct ipa_dma *bam)
{
	bam_channel_teardown(bam);
}

static u32 bam_channel_tre_max(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	/* Hardware limit is channel->tre_count - 1 */
	return channel->tre_count - (channel->tlv_count - 1);
}

static u32 bam_channel_trans_tre_max(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	return channel->tlv_count;
}

/* IPA 2.6L BAM v1.7, EE 0. Pipe registers, not the global BAM block. */
#define BAM_PIPE_CTRL(p)	(0x13000 + (p) * 0x1000)
#define BAM_PIPE_RST(p)		(0x13004 + (p) * 0x1000)
#define BAM_PIPE_IRQ_EN(p)	(0x13018 + (p) * 0x1000)
#define BAM_PIPE_SW_OFSTS(p)	(0x13800 + (p) * 0x1000)
#define BAM_PIPE_EVNT(p)	(0x13818 + (p) * 0x1000)
#define BAM_PIPE_FIFO_ADDR(p)	(0x1381C + (p) * 0x1000)
#define BAM_PIPE_FIFO_SIZES(p)	(0x13820 + (p) * 0x1000)
#define BAM_PIPE_EN		BIT(1)
#define BAM_PIPE_DIRECTION	BIT(3)	/* set for DEV_TO_MEM */
#define BAM_PIPE_SYS_MODE	BIT(5)
#define BAM_DESC_EOT		BIT(14)
#define BAM_DESC_IMME		BIT(8)	/* IPA immediate command */
#define BAM_TX_DESCS		128

struct ipa_bam_desc {
	__le32 addr;
	__le16 size;
	__le16 flags;
};

static int bam_map_regs(struct ipa_dma *bam, struct device *bam_dev)
{
	struct platform_device *pdev = to_platform_device(bam_dev);
	struct resource *res;

	if (bam->bam_regs)
		return 0;
	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -ENODEV;
	bam->bam_regs = ioremap(res->start, resource_size(res));
	if (!bam->bam_regs)
		return -ENOMEM;
	return 0;
}

/* 1 KiB is the only TX ring size that has stayed up with the modem running.
 * The bounce sits in the same 32 KiB dmaengine allocation, past that ring,
 * so the descriptor and the packet are in memory the BAM already fetches.
 */
#define BAM_TX_RING_BYTES	0x400
#define BAM_TX_BOUNCE_OFF	0x1000
#define BAM_TX_BOUNCE_MAX	0x2000

static void ipa_note(const char *msg)
{
	static const char * const paths[] = {
		"/var/log/ipa-tx.txt",
		"/boot/ipa-tx.txt",
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(paths); i++) {
		struct file *filp;
		loff_t pos = 0;

		filp = filp_open(paths[i], O_WRONLY | O_CREAT | O_APPEND, 0644);
		if (IS_ERR(filp))
			continue;
		kernel_write(filp, msg, strlen(msg), &pos);
		vfs_fsync(filp, 0);
		filp_close(filp, NULL);
	}
}


#define IPA_MARK_SIZE 1024

static void ipa_read_mark(void)
{
	void *p;
	char buf[IPA_MARK_SIZE];

	p = memremap(0xef07f000, IPA_MARK_SIZE, MEMREMAP_WB);
	if (!p) {
		ipa_note("mark unmapped\n");
		return;
	}
	memcpy(buf, p, IPA_MARK_SIZE - 1);
	buf[IPA_MARK_SIZE - 1] = 0;
	/* The next bearer must fit two frames and the route table.
	 * The previous 256-byte mark filled up on the second descriptor.
	 */
	memset(p, 0, IPA_MARK_SIZE);
	memunmap(p);
	if (memcmp(buf, "IPATX1\n", 7)) {
		ipa_note("mark empty\n");
	} else {
		ipa_note("previous ");
		ipa_note(buf + 7);
	}
	p = memremap(0xef07e000, 64, MEMREMAP_WB);
	if (p) {
		u8 tiny[16];
		char line[80];

		memcpy(tiny, p, 16);
		if (tiny[0] == 'I' && tiny[1] == 'P' && tiny[2] == 'A' &&
		    tiny[3] == '2') {
			snprintf(line, sizeof(line),
				 "snap pipe %u head %u len %u %02x%02x%02x%02x%02x%02x%02x%02x\n",
				 tiny[4], tiny[5], tiny[6] | ((u32)tiny[7] << 8),
				 tiny[8], tiny[9], tiny[10], tiny[11],
				 tiny[12], tiny[13], tiny[14], tiny[15]);
			ipa_note(line);
		} else if (tiny[0] == 'I' && tiny[1] == 'P' && tiny[2] == 'A') {
			u8 more[16];

			snprintf(line, sizeof(line),
				 "snap tag %c %08x %08x %08x\n", tiny[3],
				 *(u32 *)(tiny + 4), *(u32 *)(tiny + 8),
				 *(u32 *)(tiny + 12));
			ipa_note(line);
			memcpy(more, (u8 *)p + 16, 16);
			if (more[0] == 'I' && more[1] == 'P' && more[2] == 'A') {
				snprintf(line, sizeof(line),
					 "snap tag %c %08x %08x %08x\n", more[3],
					 *(u32 *)(more + 4), *(u32 *)(more + 8),
					 *(u32 *)(more + 12));
				ipa_note(line);
			}
		} else {
			ipa_note("snap empty\n");
		}
		memset(p, 0, 32);
		memunmap(p);
	}
}
static bool bam_fifo_phys_ok(dma_addr_t phys)
{
	if (!phys || phys > U32_MAX)
		return false;
	if (phys >= 0x40000000 && phys < 0x90000000)
		return true;
	if (phys >= 0xf0000000)
		return true;
	return false;
}

/* Receive ring for the modem-to-AP pipe.
 *
 * Fourteen buffers are posted while the modem is down. The event
 * register is the offset just past the last posted descriptor. The
 * first version refilled by writing that offset back to 0, and the
 * modem reset the SoC on the first downlink. Refills stop when the
 * next offset would wrap. The pipe is reset only from probe.
 *
 * Packet memory is real DRAM (page_to_phys). dma_alloc of the pool
 * landed at 0xfd8e0000, which this modem did not write.
 */
#define BAM_RX_NDESC		15
#define BAM_RX_RING_BYTES	((BAM_RX_NDESC + 1) * sizeof(struct ipa_bam_desc))
#define BAM_RX_FIFO_SZ		(BAM_RX_RING_BYTES - 8)
#define BAM_RX_BUF_LEN		8192
#define BAM_RX_BUF_BYTES	(BAM_RX_NDESC * BAM_RX_BUF_LEN)

struct bam_rx_state {
	struct ipa_dma *bam;
	struct device *dma_dev;
	struct ipa_channel *channel;
	u32 pipe;
	struct ipa_bam_desc *fifo;
	dma_addr_t fifo_dma;
	struct page *buf_page;
	u32 buf_order;
	u8 *bufs;
	dma_addr_t bufs_dma;
	u32 head;
	u32 tail;
	u32 last_sw;
	bool armed;
	bool open;
	u32 delivered;
	u32 dropped;
	struct delayed_work poll;
	struct net_device *netdev;
};

#define BAM_RX_MAX 2
static struct bam_rx_state bam_rx_tab[BAM_RX_MAX];

static struct bam_rx_state *bam_rx_get(u32 pipe, bool create)
{
	int i, free_slot = -1;

	for (i = 0; i < BAM_RX_MAX; i++) {
		if (bam_rx_tab[i].armed && bam_rx_tab[i].pipe == pipe)
			return &bam_rx_tab[i];
		if (free_slot < 0 && !bam_rx_tab[i].dma_dev)
			free_slot = i;
	}
	if (create && free_slot >= 0)
		return &bam_rx_tab[free_slot];
	return NULL;
}

static u32 bam_rx_inflight(u32 tail, u32 head)
{
	return (tail + BAM_RX_NDESC - head) % BAM_RX_NDESC;
}

static void bam_rx_fill(struct bam_rx_state *rx, u32 idx)
{
	struct ipa_bam_desc *desc = &rx->fifo[idx];

	desc->addr = cpu_to_le32(lower_32_bits(rx->bufs_dma +
					       idx * BAM_RX_BUF_LEN));
	desc->size = cpu_to_le16(BAM_RX_BUF_LEN);
	/* Hardware sets EOT when it finishes the packet. Posting EOT
	 * on an empty buffer makes the completion fault the pipe.
	 */
	desc->flags = 0;
}

static u32 bam_rx_pkt_len(const u8 *buf, u32 desc_len)
{
	u32 qmap;

	if (desc_len >= 4 && desc_len <= 2048) {
		qmap = 4 + ((buf[2] << 8) | buf[3]);
		if (qmap >= 4 && qmap <= desc_len)
			return qmap;
		return desc_len;
	}

	/* The size field is still the buffer capacity. The QMAP
	 * header carries the packet length.
	 */
	if (!buf)
		return 0;
	qmap = 4 + ((buf[2] << 8) | buf[3]);
	if (qmap >= 4 && qmap <= 2048)
		return qmap;
	return 0;
}

/* CAF ipa_wan_rx_pyld_hdlr() format, used when pipe 5 has status and
 * generic aggregation on (ipa wan_caf=1): repeated
 *   [32-byte status][4-byte QMAP header][QMAP len bytes][8-byte csum trailer]
 * The trailer is present when status mask bit 0x100 is set. A status
 * with pkt_len 0 closes an aggregation frame. Frames that continue in
 * the next buffer are dropped. Returns false if this is not that format.
 */
#define IPA_STATUS_LEN		32
#define IPA_STATUS_OP_PACKET	0
#define IPA_STATUS_OP_DROPPED	2
#define IPA_STATUS_OP_XLAT	6
#define IPA_STATUS_CKSUM	0x100

static bool bam_rx_deliver_status(struct bam_rx_state *rx, u8 *buf, u32 len)
{
	u32 off = 0, sent = 0;

	/* Only the WAN consumer (pipe 5, ipa_data-v2.c) carries QMAP.
	 * Pipe 2 also gets status for command-pipe DMA (source 3).
	 */
	if (rx->pipe != 5 || !rx->netdev || len < IPA_STATUS_LEN + 4 ||
	    (buf[7] & 0x1f) != rx->pipe || buf[0] > IPA_STATUS_OP_XLAT)
		return false;

	while (off + IPA_STATUS_LEN <= len) {
		const u8 *st = buf + off;
		u8 op = st[0];
		u16 mask = st[2] | ((u16)st[3] << 8);
		u16 plen = st[4] | ((u16)st[5] << 8);
		const u8 *q;
		struct sk_buff *skb;
		u32 qlen, frame;

		if ((op != IPA_STATUS_OP_PACKET && op != IPA_STATUS_OP_DROPPED &&
		     op != IPA_STATUS_OP_XLAT) || !plen) {
			off += IPA_STATUS_LEN;
			continue;
		}
		if ((st[7] & 0x1f) != rx->pipe ||
		    off + IPA_STATUS_LEN + 4 > len)
			break;
		q = st + IPA_STATUS_LEN;
		qlen = ((u32)q[2] << 8) | q[3];
		frame = 4 + qlen;
		if (off + IPA_STATUS_LEN + frame > len) {
			rx->dropped++;	/* split across buffers */
			break;
		}
		if (op == IPA_STATUS_OP_PACKET && qlen) {
			skb = netdev_alloc_skb(rx->netdev, frame + NET_IP_ALIGN);
			if (skb) {
				skb_reserve(skb, NET_IP_ALIGN);
				skb_put_data(skb, q, frame);
				/* One PDN, mux 1. A loopback from pipe 4
				 * comes back with mux 0 in the header.
				 */
				skb->data[1] = 1;
				ipa_modem_skb_rx(rx->netdev, skb);
				sent++;
			} else {
				rx->dropped++;
			}
		} else {
			rx->dropped++;
		}
		off += IPA_STATUS_LEN + frame;
		if (mask & IPA_STATUS_CKSUM)
			off += 8;
	}
	if (sent && rx->delivered < 8)
		dev_info(rx->bam->dev, "rx status pipe %u len %u frames %u\n",
			 rx->pipe, len, sent);
	return true;
}

/* The modem's first downlink is a raw IPv6 packet after a 32-byte
 * status header. Give it to rmnet as a mux-1 QMAP frame.
 */
static void bam_rx_deliver(struct bam_rx_state *rx, u8 *buf, u32 desc_len)
{
	struct sk_buff *skb;
	u8 *pkt = buf;
	u32 len = desc_len;
	u8 qmap[4];
	static bool routes_marked;

	if (rx->delivered < READ_ONCE(bam_rx_log)) {
		char hex[80 * 2 + 1];
		char note[320];
		u32 n, i;

		rx->delivered++;
		if (!routes_marked && rx->netdev) {
			routes_marked = true;
			ipa_mark_routes_dev(rx->netdev);
		}
		n = desc_len > 80 ? 80 : desc_len;
		for (i = 0; i < n; i++)
			snprintf(hex + i * 2, 3, "%02x", buf[i]);
		hex[n * 2] = 0;
		snprintf(note, sizeof(note),
			 "rx bytes pipe %u len %u op %u ex %u mask %04x plen %u src %u dst %u %s\n",
			 rx->pipe, desc_len,
			 n > 0 ? buf[0] : 0, n > 1 ? buf[1] : 0,
			 n > 3 ? (buf[2] | ((u32)buf[3] << 8)) : 0,
			 n > 5 ? (buf[4] | ((u32)buf[5] << 8)) : 0,
			 n > 6 ? (buf[6] & 0x1f) : 0,
			 n > 7 ? (buf[7] & 0x1f) : 0, hex);
		ipa_mark(note);
		dev_info(rx->bam->dev, "%s", note);
	}
	if (bam_rx_deliver_status(rx, buf, desc_len))
		return;
	/* Pipe 5 buffers carry the IP packet behind 0, 4 or 8 bytes of
	 * header: the 4-byte header the IPA inserts on this endpoint, and
	 * for AP uplink that loops back, the original QMAP header too.
	 * Take the first offset holding a well-formed IPv6 or IPv4 header
	 * whose length fits the buffer.
	 */
	len = 0;
	if (rx->pipe != 2) {
		static const u32 offs[] = { 0, 4, 8 };
		u32 k;

		for (k = 0; k < ARRAY_SIZE(offs) && !len; k++) {
			u32 o = offs[k];
			u8 *p = buf + o;
			u32 l = 0;

			if (desc_len < o + 20)
				break;
			if ((p[0] >> 4) == 6 && desc_len >= o + 40)
				l = 40 + (((u32)p[4] << 8) | p[5]);
			else if ((p[0] >> 4) == 4 && (p[0] & 0xf) >= 5)
				l = ((u32)p[2] << 8) | p[3];
			if (l >= 20 && l <= 1500 && o + l <= desc_len) {
				pkt = p;
				len = l;
			}
		}
	}
	if (!rx->netdev || !len) {
		rx->dropped++;
		return;
	}
	skb = netdev_alloc_skb(rx->netdev, len + 4 + NET_IP_ALIGN);
	if (!skb) {
		rx->dropped++;
		return;
	}
	skb_reserve(skb, NET_IP_ALIGN);
	qmap[0] = 0;
	qmap[1] = 1;
	qmap[2] = len >> 8;
	qmap[3] = len & 0xff;
	skb_put_data(skb, qmap, 4);
	skb_put_data(skb, pkt, len);
	dev_dbg(rx->bam->dev, "rx ip pipe %u len %u\n", rx->pipe, len);
	ipa_modem_skb_rx(rx->netdev, skb);
}

/* Off: the ring is posted once (14 buffers) and never wraps, the old
 * behaviour. On: reaped buffers are posted again and the event offset
 * wraps to 0 the way bam_dma does it. The earlier "wrap faults the
 * modem" result was taken while the AP was also rewriting route index
 * 7 at bearer setup, so it needs a retest. Writable at runtime:
 * /sys/module/ipa/parameters/rx_refill
 */
static bool bam_rx_refill;
module_param_named(rx_refill, bam_rx_refill, bool, 0644);
MODULE_PARM_DESC(rx_refill, "Repost RX buffers on the modem RX pipe (ring wraps)");

/* Publish free descriptors. Without rx_refill the event offset only
 * moves forward and the ring is posted once.
 */
static void bam_rx_publish(struct bam_rx_state *rx)
{
	u32 before = rx->tail;
	bool wrap = READ_ONCE(bam_rx_refill);

	while (bam_rx_inflight(rx->tail, rx->head) < BAM_RX_NDESC - 1) {
		u32 next = (rx->tail + 1) % BAM_RX_NDESC;

		if (next == 0 && !wrap)
			break;
		bam_rx_fill(rx, rx->tail);
		rx->tail = next;
	}
	if (rx->tail == before)
		return;
	wmb();
	writel_relaxed(rx->tail * sizeof(struct ipa_bam_desc),
		       rx->bam->bam_regs + BAM_PIPE_EVNT(rx->pipe));
}

/* How the RX poll finds completed descriptors. Writable at runtime:
 * /sys/module/ipa/parameters/rx_mode
 *   0  read the pipe's SW_OFSTS register every 10 ms (old behaviour)
 *   1  read no pipe register while polling: the BAM writes the received
 *      length back into the descriptor in RAM, so scan that instead
 *   2  like 0, but stop polling a pipe after its first completion
 * The SoC resets within ~100 ms of the first pipe 5 completion with no
 * kernel message. Modes 1 and 2 tell whether the AP's next register
 * read of that pipe is what stalls the bus.
 */
static int bam_rx_mode;
module_param_named(rx_mode, bam_rx_mode, int, 0644);
MODULE_PARM_DESC(rx_mode, "RX completion poll: 0 register, 1 descriptor memory, 2 register then stop");

static bool bam_rx_desc_done(const struct ipa_bam_desc *desc)
{
	return le16_to_cpu(desc->size) != BAM_RX_BUF_LEN ||
	       le16_to_cpu(desc->flags) != 0;
}

static u32 bam_rx_mem_index(struct bam_rx_state *rx)
{
	u32 idx = rx->head;

	dma_rmb();
	while (idx != rx->tail && bam_rx_desc_done(&rx->fifo[idx]))
		idx = (idx + 1) % BAM_RX_NDESC;
	return idx;
}

static void bam_rx_reap(struct bam_rx_state *rx)
{
	u32 sw, idx;

	if (READ_ONCE(bam_rx_mode) == 1) {
		idx = bam_rx_mem_index(rx);
		sw = idx * sizeof(struct ipa_bam_desc);
	} else {
		sw = readl_relaxed(rx->bam->bam_regs +
				   BAM_PIPE_SW_OFSTS(rx->pipe));
		sw &= 0xffff;
		if (sw >= BAM_RX_FIFO_SZ)
			sw %= BAM_RX_FIFO_SZ;
		idx = sw / sizeof(struct ipa_bam_desc);
		if (idx >= BAM_RX_NDESC)
			idx = 0;
	}

	if (sw != rx->last_sw) {
		char note[400];
		char hex[40 * 2 + 1];
		int n;
		u32 i, nbytes, nlen = 0;
		u8 *buf = NULL;

		n = snprintf(note, sizeof(note),
			     "rx pipe %u sw %u->%u head %u\n",
			     rx->pipe, rx->last_sw, sw, rx->head);
		dma_rmb();
		if (rx->head != idx) {
			struct ipa_bam_desc *desc = &rx->fifo[rx->head];
			void *snap;

			buf = rx->bufs + rx->head * BAM_RX_BUF_LEN;
			nlen = le16_to_cpu(desc->size);
			nbytes = nlen > 40 ? 40 : nlen;
			/* Sixteen bytes at a fixed address, before the
			 * longer text. The text copy was cut off on the
			 * descriptor that arrives with the reset.
			 */
			snap = memremap(0xef07e000, 64, MEMREMAP_WB);
			if (snap) {
				u8 tiny[16];

				tiny[0] = 'I';
				tiny[1] = 'P';
				tiny[2] = 'A';
				tiny[3] = '2';
				tiny[4] = rx->pipe;
				tiny[5] = rx->head;
				tiny[6] = nlen;
				tiny[7] = nlen >> 8;
				memcpy(tiny + 8, buf, 8);
				memcpy(snap, tiny, 16);
				memunmap(snap);
			}
			for (i = 0; i < nbytes; i++)
				snprintf(hex + i * 2, 3, "%02x", buf[i]);
			hex[nbytes * 2] = 0;
			snprintf(note + n, sizeof(note) - n,
				 "rx now len %u %s\n", nlen, hex);
		}
		rx->last_sw = sw;
		ipa_mark(note);
		dev_info(rx->bam->dev, "%s", note);
	}

	dma_rmb();
	while (rx->head != idx) {
		struct ipa_bam_desc *desc = &rx->fifo[rx->head];
		u32 desc_len = le16_to_cpu(desc->size);
		u8 *buf = rx->bufs + rx->head * BAM_RX_BUF_LEN;

		bam_rx_deliver(rx, buf, desc_len);
		rx->head = (rx->head + 1) % BAM_RX_NDESC;
	}
	if (READ_ONCE(bam_rx_refill))
		bam_rx_publish(rx);
}

static void bam_rx_poll(struct work_struct *work)
{
	struct bam_rx_state *rx = container_of(work, struct bam_rx_state,
					       poll.work);

	if (!READ_ONCE(rx->open) || !rx->armed || !rx->bam->bam_regs)
		return;

	bam_rx_reap(rx);
	if (READ_ONCE(bam_rx_mode) == 2 && rx->last_sw) {
		dev_info(rx->bam->dev, "rx pipe %u poll stopped (rx_mode 2)\n",
			 rx->pipe);
		return;
	}
	if (READ_ONCE(rx->open))
		schedule_delayed_work(&rx->poll, msecs_to_jiffies(10));
}

static void bam_rx_kick(struct bam_rx_state *rx)
{
	void __iomem *base = rx->bam->bam_regs;
	u32 addr, ctrl, sw;
	char note[180];

	addr = readl_relaxed(base + BAM_PIPE_FIFO_ADDR(rx->pipe));
	ctrl = readl_relaxed(base + BAM_PIPE_CTRL(rx->pipe));
	sw = readl_relaxed(base + BAM_PIPE_SW_OFSTS(rx->pipe)) & 0xffff;
	snprintf(note, sizeof(note),
		 "rx kick fifo %08x ctrl %08x sw %u\n", addr, ctrl, sw);
	ipa_note(note);
	dev_info(rx->bam->dev, "%s", note);

	if (addr != lower_32_bits(rx->fifo_dma) || !(ctrl & BAM_PIPE_EN)) {
		writel_relaxed(lower_32_bits(rx->fifo_dma),
			       base + BAM_PIPE_FIFO_ADDR(rx->pipe));
		writel_relaxed(BAM_RX_FIFO_SZ,
			       base + BAM_PIPE_FIFO_SIZES(rx->pipe));
		writel_relaxed(0, base + BAM_PIPE_IRQ_EN(rx->pipe));
		wmb();
		writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE |
			       BAM_PIPE_DIRECTION,
			       base + BAM_PIPE_CTRL(rx->pipe));
		ipa_note("rx pipe reprogrammed\n");
		sw = 0;
	}

	if (sw >= BAM_RX_FIFO_SZ)
		sw %= BAM_RX_FIFO_SZ;
	rx->head = sw / sizeof(struct ipa_bam_desc);
	if (rx->head >= BAM_RX_NDESC)
		rx->head = 0;
	rx->tail = rx->head;
	bam_rx_publish(rx);

	addr = readl_relaxed(base + BAM_PIPE_FIFO_ADDR(rx->pipe));
	ctrl = readl_relaxed(base + BAM_PIPE_CTRL(rx->pipe));
	snprintf(note, sizeof(note),
		 "rx posted head %u tail %u evnt %u fifo %08x ctrl %08x\n",
		 rx->head, rx->tail,
		 rx->tail * (u32)sizeof(struct ipa_bam_desc), addr, ctrl);
	ipa_note(note);
	dev_info(rx->bam->dev, "%s", note);
}

static int bam_arm_rx_pipe(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];
	struct bam_rx_state *rx;
	struct device *dma_dev;
	char note[160];
	int ret;

	if (channel->command || channel->toward_ipa)
		return 0;
	rx = bam_rx_get(channel_id, true);
	if (!rx)
		return -ENOMEM;
	if (rx->armed)
		return 0;
	if (!channel->dma_chan || IS_ERR(channel->dma_chan))
		return -ENODEV;

	dma_dev = channel->dma_chan->device->dev;
	ret = bam_map_regs(bam, dma_dev);
	if (ret)
		return ret;

	ret = pm_runtime_get_sync(dma_dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dma_dev);
		return ret;
	}

	rx->fifo_dma = 0;
	rx->bufs_dma = 0;
	rx->fifo = dma_alloc_wc(dma_dev, BAM_RX_RING_BYTES, &rx->fifo_dma,
				GFP_KERNEL);
	rx->bufs = dma_alloc_wc(dma_dev, BAM_RX_BUF_BYTES, &rx->bufs_dma,
				GFP_KERNEL);
	if (!rx->fifo || !rx->bufs || !bam_fifo_phys_ok(rx->fifo_dma) ||
	    !bam_fifo_phys_ok(rx->bufs_dma)) {
		snprintf(note, sizeof(note),
			 "rx alloc failed fifo %pad bufs %pad\n",
			 &rx->fifo_dma, &rx->bufs_dma);
		ipa_note(note);
		dev_err(bam->dev, "%s", note);
		if (rx->fifo)
			dma_free_wc(dma_dev, BAM_RX_RING_BYTES, rx->fifo,
				    rx->fifo_dma);
		if (rx->bufs)
			dma_free_wc(dma_dev, BAM_RX_BUF_BYTES, rx->bufs,
				    rx->bufs_dma);
		rx->fifo = NULL;
		rx->bufs = NULL;
		pm_runtime_mark_last_busy(dma_dev);
		pm_runtime_put_autosuspend(dma_dev);
		return -ENOMEM;
	}
	memset(rx->fifo, 0, BAM_RX_RING_BYTES);
	memset(rx->bufs, 0, BAM_RX_BUF_BYTES);

	rx->bam = bam;
	rx->dma_dev = dma_dev;
	rx->channel = channel;
	rx->pipe = channel_id;
	INIT_DELAYED_WORK(&rx->poll, bam_rx_poll);

	/* Modem is down. One reset puts the pipe into a known state.
	 * Refills after this do not reset it.
	 */
	writel_relaxed(1, bam->bam_regs + BAM_PIPE_RST(channel_id));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_RST(channel_id));
	wmb();

	writel_relaxed(lower_32_bits(rx->fifo_dma),
		       bam->bam_regs + BAM_PIPE_FIFO_ADDR(channel_id));
	writel_relaxed(BAM_RX_FIFO_SZ,
		       bam->bam_regs + BAM_PIPE_FIFO_SIZES(channel_id));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_IRQ_EN(channel_id));
	wmb();
	writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE | BAM_PIPE_DIRECTION,
		       bam->bam_regs + BAM_PIPE_CTRL(channel_id));

	rx->head = 0;
	rx->tail = 0;
	bam_rx_publish(rx);
	channel->primed = true;
	rx->armed = true;

	snprintf(note, sizeof(note),
		 "rx ring pipe %u fifo %08x bufs %08x evnt %u\n",
		 channel_id, lower_32_bits(rx->fifo_dma),
		 lower_32_bits(rx->bufs_dma),
		 rx->tail * (u32)sizeof(struct ipa_bam_desc));
	ipa_note(note);
	dev_info(bam->dev, "%s", note);

	pm_runtime_mark_last_busy(dma_dev);
	pm_runtime_put_autosuspend(dma_dev);
	return 0;
}

static void bam_rx_free_one(struct bam_rx_state *rx)
{
	if (!rx->dma_dev)
		return;
	WRITE_ONCE(rx->open, false);
	if (rx->armed) {
		cancel_delayed_work_sync(&rx->poll);
		cancel_delayed_work_sync(&rx->poll);
	}
	if (rx->fifo)
		dma_free_wc(rx->dma_dev, BAM_RX_RING_BYTES, rx->fifo,
			    rx->fifo_dma);
	if (rx->bufs)
		dma_free_wc(rx->dma_dev, BAM_RX_BUF_BYTES, rx->bufs,
			    rx->bufs_dma);
	memset(rx, 0, sizeof(*rx));
}

static void bam_rx_free(void)
{
	int i;

	for (i = 0; i < BAM_RX_MAX; i++)
		bam_rx_free_one(&bam_rx_tab[i]);
}

static void bam_pipe_rst(struct ipa_dma *bam, u32 pipe)
{
	writel_relaxed(1, bam->bam_regs + BAM_PIPE_RST(pipe));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_RST(pipe));
}

/* Reset only AP data pipes 2, 4 and 5. Reading or resetting modem
 * pipes 6..9 stalls the bus and resets the SoC. pipes_dirty stays 0,
 * so the first INIT_DRIVER of this module omits is_ssr_bootup.
 */
static void bam_cmd_reset(struct ipa_dma *bam);

void bam_prepare_modem_boot(struct ipa_dma *bam)
{
	struct ipa_channel *tx;
	int i;

	if (!bam || !bam->bam_regs)
		return;
	bam->boot_gen++;
	bam->pipes_dirty = 0;
	dev_info(bam->dev, "bam prepare gen %u\n", bam->boot_gen);

	/* The immediate-command ring must not depend on pipe 4. It used to
	 * be reset only at the end of this function, after a return taken
	 * whenever pipe 4 was not primed yet (it is primed at netdev open,
	 * after the modem powers up). bam_cmd.ready then stayed false and
	 * every FILTER_INIT/ROUTING_INIT was dropped, so the IPA looked up
	 * rules through table pointers that were never loaded.
	 */
	bam_cmd_reset(bam);

	for (i = 0; i < BAM_RX_MAX; i++) {
		struct bam_rx_state *rx = &bam_rx_tab[i];

		if (!rx->armed || rx->bam != bam)
			continue;
		WRITE_ONCE(rx->open, false);
		cancel_delayed_work_sync(&rx->poll);
		bam_pipe_rst(bam, rx->pipe);
		wmb();
		writel_relaxed(lower_32_bits(rx->fifo_dma),
			       bam->bam_regs + BAM_PIPE_FIFO_ADDR(rx->pipe));
		writel_relaxed(BAM_RX_FIFO_SZ,
			       bam->bam_regs + BAM_PIPE_FIFO_SIZES(rx->pipe));
		writel_relaxed(0, bam->bam_regs + BAM_PIPE_IRQ_EN(rx->pipe));
		wmb();
		writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE |
			       BAM_PIPE_DIRECTION,
			       bam->bam_regs + BAM_PIPE_CTRL(rx->pipe));
		rx->head = 0;
		rx->tail = 0;
		rx->last_sw = 0;
		rx->delivered = 0;
		bam_rx_publish(rx);
	}
	if (bam->channel_count <= 4)
		return;
	tx = &bam->channel[4];
	if (!tx->primed || !tx->tx_fifo)
		return;
	bam_pipe_rst(bam, 4);
	wmb();
	memset(tx->tx_fifo, 0, BAM_TX_RING_BYTES);
	tx->tx_tail = 0;
	wmb();
	writel_relaxed(lower_32_bits(tx->tx_fifo_dma),
		       bam->bam_regs + BAM_PIPE_FIFO_ADDR(4));
	writel_relaxed(BAM_TX_RING_BYTES - 8,
		       bam->bam_regs + BAM_PIPE_FIFO_SIZES(4));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_IRQ_EN(4));
	wmb();
	writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE,
		       bam->bam_regs + BAM_PIPE_CTRL(4));
}

/* Immediate commands are BAM flag bit 8 with the opcode in the size
 * field. dmaengine's DMA_PREP_CMD sets bit 11, so those descriptors
 * never load the filter cache. Pipe 3 is reclaimed here, before the
 * modem starts, and used only for these commands afterwards.
 */
#define BAM_CMD_DESCS 32

struct bam_cmd_ring {
	struct ipa_bam_desc *ring;
	dma_addr_t dma;
	u32 tail;
	bool ready;
};

static struct bam_cmd_ring bam_cmd;

static void bam_cmd_reset(struct ipa_dma *bam)
{
	u32 sw;

	if (!bam || !bam->bam_regs || !bam->dev)
		return;
	if (!bam_cmd.ring) {
		bam_cmd.ring = dma_alloc_coherent(bam->dev, BAM_CMD_DESCS * 8,
						  &bam_cmd.dma, GFP_KERNEL);
		if (!bam_cmd.ring)
			return;
	}
	memset(bam_cmd.ring, 0, BAM_CMD_DESCS * 8);
	bam_pipe_rst(bam, 3);
	wmb();
	writel_relaxed(lower_32_bits(bam_cmd.dma),
		       bam->bam_regs + BAM_PIPE_FIFO_ADDR(3));
	writel_relaxed(BAM_CMD_DESCS * 8 - 8,
		       bam->bam_regs + BAM_PIPE_FIFO_SIZES(3));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_IRQ_EN(3));
	wmb();
	writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE,
		       bam->bam_regs + BAM_PIPE_CTRL(3));
	bam_cmd.tail = 0;
	bam_cmd.ready = true;
	sw = readl_relaxed(bam->bam_regs + BAM_PIPE_SW_OFSTS(3)) & 0xffff;
	dev_info(bam->dev, "cmd pipe reset fifo %08x sw %u\n",
		 lower_32_bits(bam_cmd.dma), sw);
}

int bam_post_immediate(struct ipa_dma *bam, u16 opcode, dma_addr_t payload)
{
	struct ipa_bam_desc *desc;
	u32 before, after, i;

	/* ipa_mem_setup() runs before any data pipe has mapped the BAM. */
	/* channel_count is not set on v2 BAM; channel 3 is the command TX
	 * channel from ipa_data-v2.c and is requested at bam_init().
	 */
	if (bam && !bam->bam_regs &&
	    bam->channel[3].dma_chan && !IS_ERR(bam->channel[3].dma_chan))
		bam_map_regs(bam, bam->channel[3].dma_chan->device->dev);
	if (!bam || !bam->bam_regs) {
		pr_err("ipa: imm op %u: no BAM registers\n", opcode);
		return -ENODEV;
	}
	if (!bam_cmd.ready)
		bam_cmd_reset(bam);
	if (!bam_cmd.ready) {
		dev_err(bam->dev, "imm op %u: command ring not ready\n", opcode);
		return -ENODEV;
	}
	/* The ring is linear (no wrap). Start over when it is full; the
	 * IPA has consumed everything before (each post waits for it).
	 */
	if (bam_cmd.tail >= BAM_CMD_DESCS - 1)
		bam_cmd_reset(bam);
	desc = &bam_cmd.ring[bam_cmd.tail];
	desc->addr = cpu_to_le32(lower_32_bits(payload));
	desc->size = cpu_to_le16(opcode);
	desc->flags = cpu_to_le16(BAM_DESC_IMME | BAM_DESC_EOT);
	before = readl_relaxed(bam->bam_regs + BAM_PIPE_SW_OFSTS(3)) & 0xffff;
	bam_cmd.tail++;
	wmb();
	writel_relaxed(bam_cmd.tail * sizeof(*desc),
		       bam->bam_regs + BAM_PIPE_EVNT(3));
	after = before;
	for (i = 0; i < 20; i++) {
		usleep_range(500, 800);
		after = readl_relaxed(bam->bam_regs + BAM_PIPE_SW_OFSTS(3));
		after &= 0xffff;
		if (after != before)
			break;
	}
	dev_info(bam->dev, "imm op %u sw %u -> %u\n", opcode, before, after);
	return after == before ? -ETIMEDOUT : 0;
}

void bam_rx_open(struct ipa_dma *bam, struct net_device *netdev)
{
	int i;

	for (i = 0; i < BAM_RX_MAX; i++) {
		struct bam_rx_state *rx = &bam_rx_tab[i];
		int ret;

		if (!rx->armed || rx->bam != bam)
			continue;
		rx->netdev = netdev;
		rx->delivered = 0;
		rx->dropped = 0;
		ret = pm_runtime_get_sync(rx->dma_dev);
		if (ret < 0) {
			pm_runtime_put_noidle(rx->dma_dev);
			dev_err(bam->dev, "rx open power %d\n", ret);
			continue;
		}
		bam_rx_kick(rx);
		WRITE_ONCE(rx->open, true);
		schedule_delayed_work(&rx->poll, msecs_to_jiffies(10));
	}
}

void bam_rx_stop(struct ipa_dma *bam)
{
	int i;

	for (i = 0; i < BAM_RX_MAX; i++) {
		struct bam_rx_state *rx = &bam_rx_tab[i];

		if (!rx->armed || rx->bam != bam)
			continue;
		WRITE_ONCE(rx->open, false);
		cancel_delayed_work_sync(&rx->poll);
		cancel_delayed_work_sync(&rx->poll);
		rx->netdev = NULL;
		pm_runtime_mark_last_busy(rx->dma_dev);
		pm_runtime_put_autosuspend(rx->dma_dev);
	}
}

/* Point the AP-to-modem pipe at the ring bam_dma already allocated.
 * No pipe reset and no dummy descriptor. A reset, or a dummy left for
 * the modem to consume, takes the chip down. The ring is enabled when
 * the netdev opens, and the doorbell waits for a real packet.
 */
int bam_arm_tx_pipe(struct ipa_dma *bam, u32 channel_id)
{
	ipa_read_mark();
	struct ipa_channel *channel = &bam->channel[channel_id];
	struct ipa_bam_chan_view *view;
	struct device *bam_dev;
	char note[180];
	u32 rb, ctl, sz;
	int ret;

	if (channel->primed)
		return 0;
	if (!channel->dma_chan || IS_ERR(channel->dma_chan))
		return -ENODEV;

	bam_dev = channel->dma_chan->device->dev;
	ret = bam_map_regs(bam, bam_dev);
	if (ret)
		return ret;

	ret = pm_runtime_get_sync(bam_dev);
	if (ret < 0) {
		pm_runtime_put_noidle(bam_dev);
		return ret;
	}

	view = container_of(channel->dma_chan, struct ipa_bam_chan_view,
			    vc.chan);
	if (view->id != channel_id || !view->fifo_virt ||
	    !bam_fifo_phys_ok(view->fifo_phys)) {
		snprintf(note, sizeof(note),
			 "arm refuse pipe %u view id %u fifo %pad\n",
			 channel_id, view->id, &view->fifo_phys);
		ipa_note(note);
		dev_err(bam->dev, "%s", note);
		pm_runtime_mark_last_busy(bam_dev);
		pm_runtime_put_autosuspend(bam_dev);
		return -EIO;
	}

	snprintf(note, sizeof(note), "arming pipe %u native %08x\n",
		 channel_id, lower_32_bits(view->fifo_phys));
	ipa_note(note);

	/* Modem init asserts unless this pipe's software offset is 0.
	 * A previous session leaves it advanced. The modem is not
	 * running during probe. No dummy descriptor is posted.
	 */
	writel_relaxed(1, bam->bam_regs + BAM_PIPE_RST(channel_id));
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_RST(channel_id));
	wmb();

	memset(view->fifo_virt, 0, BAM_TX_RING_BYTES);
	channel->tx_fifo = view->fifo_virt;
	channel->tx_fifo_dma = view->fifo_phys;
	channel->tx_tail = 0;
	channel->tx_limit = (BAM_TX_RING_BYTES / sizeof(struct ipa_bam_desc)) - 1;

	wmb();
	writel_relaxed(lower_32_bits(view->fifo_phys),
		       bam->bam_regs + BAM_PIPE_FIFO_ADDR(channel_id));
	writel_relaxed(BAM_TX_RING_BYTES - 8,
		       bam->bam_regs + BAM_PIPE_FIFO_SIZES(channel_id));
	/* Pipe IRQs stay off. bam_dma does not own the descriptors. */
	writel_relaxed(0, bam->bam_regs + BAM_PIPE_IRQ_EN(channel_id));
	wmb();
	writel_relaxed(BAM_PIPE_EN | BAM_PIPE_SYS_MODE,
		       bam->bam_regs + BAM_PIPE_CTRL(channel_id));

	channel->primed = true;
	rb = readl_relaxed(bam->bam_regs + BAM_PIPE_FIFO_ADDR(channel_id));
	ctl = readl_relaxed(bam->bam_regs + BAM_PIPE_CTRL(channel_id));
	sz = readl_relaxed(bam->bam_regs + BAM_PIPE_FIFO_SIZES(channel_id));
	snprintf(note, sizeof(note),
		 "armed pipe %u fifo %08x readback %08x ctrl %08x sz %08x\n",
		 channel_id, lower_32_bits(view->fifo_phys), rb, ctl, sz);
	ipa_note(note);
	dev_info(bam->dev, "%s", note);

	pm_runtime_mark_last_busy(bam_dev);
	pm_runtime_put_autosuspend(bam_dev);
	return 0;
}


/* Survives the reset that follows a bad doorbell. ramoops is
 * 0xef000000-0xef07ffff. This mark is the last 1 KiB of that
 * region. Later notes append so a second pipe does not erase
 * the first. Not safe from softirq.
 */
static DEFINE_MUTEX(ipa_mark_lock);

void ipa_mark(const char *msg)
{
	void *p;
	size_t n = strlen(msg);
	size_t used;

	mutex_lock(&ipa_mark_lock);
	p = memremap(0xef07f000, IPA_MARK_SIZE, MEMREMAP_WB);
	if (p) {
		if (memcmp(p, "IPATX1\n", 7)) {
			memcpy(p, "IPATX1\n", 7);
			used = 7;
		} else {
			used = strnlen(p, IPA_MARK_SIZE - 1);
			if (used < 7)
				used = 7;
		}
		if (used < IPA_MARK_SIZE - 1) {
			size_t room = IPA_MARK_SIZE - 1 - used;

			if (n > room)
				n = room;
			memcpy((char *)p + used, msg, n);
			((char *)p)[used + n] = 0;
		}
		memunmap(p);
	}
	mutex_unlock(&ipa_mark_lock);
}
static void bam_tx_submit(struct ipa_channel *channel, struct ipa_trans *trans)
{
	struct ipa_bam_desc *fifo = channel->tx_fifo;
	struct ipa_bam_desc *desc;
	struct sk_buff *skb = trans->data;
	void *bounce;
	u32 len, tail, evnt, addr;
	char note[200];
	u8 prev[8];

	if (!channel->primed || !fifo || !channel->dma_subsys->bam_regs)
		return;
	if (!skb || !skb->len || skb->len > BAM_TX_BOUNCE_MAX)
		return;
	if (channel->tx_tail >= channel->tx_limit)
		return;

	len = skb->len;
	bounce = (u8 *)fifo + BAM_TX_BOUNCE_OFF;
	if (skb_copy_bits(skb, 0, bounce, len))
		return;

	addr = lower_32_bits(channel->tx_fifo_dma + BAM_TX_BOUNCE_OFF);
	tail = channel->tx_tail;
	desc = &fifo[tail];
	desc->addr = cpu_to_le32(addr);
	desc->size = cpu_to_le16(len);
	desc->flags = cpu_to_le16(BAM_DESC_EOT);
	channel->tx_tail = tail + 1;
	wmb();

	memset(prev, 0, sizeof(prev));
	memcpy(prev, bounce, min_t(u32, len, sizeof(prev)));
	evnt = readl_relaxed(channel->dma_subsys->bam_regs +
			     BAM_PIPE_EVNT(trans->channel_id));
	snprintf(note, sizeof(note),
		 "tx pipe %u desc %08x len %u tail %u evnt %u %02x%02x%02x%02x%02x%02x%02x%02x\n",
		 trans->channel_id, addr, len, channel->tx_tail, evnt,
		 prev[0], prev[1], prev[2], prev[3],
		 prev[4], prev[5], prev[6], prev[7]);
	dev_info(channel->dma_subsys->dev, "%s", note);

	writel_relaxed(channel->tx_tail * sizeof(*fifo),
		       channel->dma_subsys->bam_regs +
		       BAM_PIPE_EVNT(trans->channel_id));
}

static int bam_channel_start(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	if (!channel->toward_ipa || channel->command || channel->primed)
		return 0;
	return bam_arm_tx_pipe(bam, channel_id);
}

static int bam_channel_stop(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	/* terminate resets a pipe that has dmaengine descriptors. */
	if (channel->primed)
		return 0;
	return dmaengine_terminate_sync(channel->dma_chan);
}

static void bam_channel_reset(struct ipa_dma *bam, u32 channel_id, bool doorbell)
{
	bam_channel_stop(bam, channel_id);
}

static int bam_channel_suspend(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	/* Pausing writes P_HALT. Leave the armed data pipe alone. */
	if (channel->primed)
		return 0;
	return dmaengine_pause(channel->dma_chan);
}

static int bam_channel_resume(struct ipa_dma *bam, u32 channel_id)
{
	struct ipa_channel *channel = &bam->channel[channel_id];

	if (channel->primed)
		return 0;
	return dmaengine_resume(channel->dma_chan);
}

static void bam_suspend(struct ipa_dma *bam)
{
	/* No-op for now */
}

static void bam_resume(struct ipa_dma *bam)
{
	/* No-op for now */
}

static void bam_trans_callback(void *arg)
{
	ipa_trans_complete(arg);
}

static void bam_trans_commit(struct ipa_trans *trans, bool unused)
{
	struct ipa_channel *channel = &trans->dma_subsys->channel[trans->channel_id];

	if (channel->toward_ipa && !channel->command) {
		bam_tx_submit(channel, trans);
		return;
	}

	/* DMA_PREP_CMD is BAM bit 11. IPA executes an immediate command
	 * only when bit 8 is set and the size field is the opcode.
	 * Leave the command pipe alone here; bam_post_immediate() owns it.
	 */
	if (channel->command) {
		struct ipa_cmd_info *ci = trans->info;
		struct scatterlist *csg;
		u32 ci_n;

		/* Execute the commands. Completing the transaction without
		 * posting them is how HDR_INIT_LOCAL (ipa_mem_setup), the
		 * filter/route table init (ipa_table_setup) and the mux route
		 * (ipa_wan_mux_register) were all silently dropped, leaving
		 * the IPA with an unset header base and table pointers.
		 */
		for_each_sg(trans->sgl, csg, trans->used, ci_n) {
			enum ipa_cmd_opcode op = ci ? ci[ci_n].opcode : IPA_CMD_NONE;
			int r;

			if (op == IPA_CMD_NONE)
				continue;
			r = bam_post_immediate(trans->dma_subsys, op,
					       sg_dma_address(csg));
			if (r)
				dev_err(trans->dma_subsys->dev,
					"imm op %u payload %pad failed %d\n",
					op, &sg_dma_address(csg), r);
		}
		complete(&trans->completion);
		return;
	}

	/* dmaengine's first submit resets the pipe. The native RX ring
	 * owns this channel; a reset after the modem has booted takes
	 * the SoC down.
	 */
	if (!channel->toward_ipa && channel->primed) {
		complete(&trans->completion);
		return;
	}

	enum ipa_cmd_opcode opcode = IPA_CMD_NONE;
	struct ipa_cmd_info *info;
	struct scatterlist *sg;
	u32 byte_count = 0;
	u32 i;
	enum dma_transfer_direction direction;

	if (channel->toward_ipa)
		direction = DMA_MEM_TO_DEV;
	else
		direction = DMA_DEV_TO_MEM;

	/* assert(trans->used > 0); */

	info = trans->info ? &trans->info[0] : NULL;
	for_each_sg(trans->sgl, sg, trans->used, i) {
		bool last_tre = i == trans->used - 1;
		dma_addr_t addr = sg_dma_address(sg);
		u32 len = sg_dma_len(sg);
		u32 dma_flags = 0;
		struct dma_async_tx_descriptor *desc;

		byte_count += len;
		if (info)
			opcode = info++->opcode;

		if (opcode != IPA_CMD_NONE) {
			len = opcode;
			dma_flags |= DMA_PREP_CMD;
		}

		if (last_tre)
			dma_flags |= DMA_PREP_INTERRUPT;

		if (!channel->dma_chan || IS_ERR(channel->dma_chan)) {
			dev_err(trans->dma_subsys->dev, "no BAM channel %u\n", trans->channel_id);
			complete(&trans->completion);
			return;
		}

		desc = dmaengine_prep_slave_single(channel->dma_chan, addr, len,
				direction, dma_flags);
		if (!desc) {
			dev_err(trans->dma_subsys->dev,
				 "BAM DMA prep failed channel %u len %u\n",
				 trans->channel_id, len);
			complete(&trans->completion);
			return;
		}

		if (last_tre) {
			desc->callback = bam_trans_callback;
			desc->callback_param = trans;
		}

		desc->cookie = dmaengine_submit(desc);

		if (last_tre)
			trans->cookie = desc->cookie;

		if (direction == DMA_DEV_TO_MEM)
			dmaengine_desc_attach_metadata(desc, &trans->len, sizeof(trans->len));
	}

	if (channel->toward_ipa) {
		/* We record TX bytes when they are sent */
		trans->len = byte_count;
		trans->trans_count = channel->trans_count;
		trans->byte_count = channel->byte_count;
		channel->trans_count++;
		channel->byte_count += byte_count;
	}

	ipa_trans_move_pending(trans);

	dma_async_issue_pending(channel->dma_chan);
}

/* Initialize the BAM DMA channels
 * Actual hw init is handled by the BAM_DMA driver
 */
int bam_init(struct ipa_dma *bam, struct platform_device *pdev,
		enum ipa_version version, u32 count,
		const struct ipa_gsi_endpoint_data *data)
{
	struct device *dev = &pdev->dev;
	int ret;

	bam->dev = dev;
	bam->version = version;
	bam->setup = bam_setup;
	bam->teardown = bam_teardown;
	bam->exit = bam_exit;
	bam->suspend = bam_suspend;
	bam->resume = bam_resume;
	bam->channel_tre_max = bam_channel_tre_max;
	bam->channel_trans_tre_max = bam_channel_trans_tre_max;
	bam->channel_start = bam_channel_start;
	bam->channel_stop = bam_channel_stop;
	bam->channel_reset = bam_channel_reset;
	bam->channel_suspend = bam_channel_suspend;
	bam->channel_resume = bam_channel_resume;
	bam->trans_commit = bam_trans_commit;

	bam->dummy_dev = alloc_netdev_dummy(0);
	if (!bam->dummy_dev)
		return -ENOMEM;

	ret = bam_channel_init(bam, count, data);
	if (ret)
		return ret;

	mutex_init(&bam->mutex);

	return 0;
}
