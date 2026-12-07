// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2014-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2018-2021 Linaro Ltd.
 */

#include <linux/dma-mapping.h>
#include <linux/errno.h>
#include <linux/if_arp.h>
#include <linux/netdevice.h>
#include <linux/skbuff.h>
#include <linux/if_rmnet.h>
#include <linux/pm_runtime.h>
#include <linux/remoteproc/qcom_rproc.h>

#include "ipa.h"
#include "ipa_data.h"
#include "ipa_endpoint.h"
#include "ipa_table.h"
#include "ipa_mem.h"
#include "ipa_modem.h"
#include "ipa_smp2p.h"
#include "ipa_qmi.h"
#include "ipa_qmi_filter.h"
#include "ipa_uc.h"
#include "ipa_power.h"
#include "ipa_dma.h"
#include "ipa_reg.h"

#define IPA_NETDEV_NAME		"rmnet_ipa%d"
#define IPA_NETDEV_TAILROOM	0	/* for padding by mux layer */
#define IPA_NETDEV_TIMEOUT	10	/* seconds */

enum ipa_modem_state {
	IPA_MODEM_STATE_STOPPED	= 0,
	IPA_MODEM_STATE_STARTING,
	IPA_MODEM_STATE_RUNNING,
	IPA_MODEM_STATE_STOPPING,
};

/**
 * struct ipa_priv - IPA network device private data
 * @ipa:	IPA pointer
 * @work:	Work structure used to wake the modem netdev TX queue
 */
struct ipa_priv {
	struct ipa *ipa;
	struct work_struct work;
};

/* The filter SRAM read back as uninitialized words after the modem
 * booted. A bearer start then resets the SoC before any buffer
 * completes. Install a real bitmap, point every endpoint at the
 * zero rule, and point pipe 4 at one rule that routes to pipe 9.
 */
static void *ipa_ul_rule_virt;
static dma_addr_t ipa_ul_rule_dma;

void ipa_mark(const char *msg);

/* Route words at the moment a buffer completes. The table at open
 * is not the table the bearer installs, and dmesg does not survive
 * the reset that follows.
 */
void ipa_mark_routes_dev(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	char note[420];
	u32 base;
	int n;

	if (!ipa->mem_virt)
		return;
	n = scnprintf(note, sizeof(note), "rt");
	for (base = 0x348; base <= 0x388; base += 0x40) {
		u32 i;

		n += scnprintf(note + n, sizeof(note) - n,
			       base == 0x348 ? " v4" : " v6");
		for (i = 0; i < 10; i++) {
			u32 word = 0;

			if (ipa->mem_offset + base + (i + 1) * 4 <= ipa->mem_size)
				memcpy(&word, ipa->mem_virt + ipa->mem_offset +
				       base + i * 4, 4);
			n += scnprintf(note + n, sizeof(note) - n, " %08x", word);
		}
	}
	scnprintf(note + n, sizeof(note) - n, "\n");
	dev_info(&ipa->pdev->dev, "%s", note);
	ipa_mark(note);
}

static void ipa_sram_writel(struct ipa *ipa, u32 off, u32 val)
{
	void *addr = ipa->mem_virt + ipa->mem_offset + off;

	memcpy(addr, &val, sizeof(val));
	wmb();
}

/* Status with the checksum and aggregation bits set makes the modem
 * assert in ipa_dl_prdcr_status_gen_proc. These registers select that.
 */
/* Write an endpoint register only if it differs. The transmit path calls
 * this per packet; a store to a live endpoint register is what CAF never
 * does.
 */
static void ipa_reg_set(struct ipa *ipa, u32 off, u32 val)
{
	if (ioread32(ipa->reg_virt + off) != val)
		iowrite32(val, ipa->reg_virt + off);
}

static void ipa_wan_quiet(struct ipa *ipa, u32 ep)
{
	ipa_reg_set(ipa, ipa_reg_endp_status_n_offset(ipa->version, ep), 0);
	ipa_reg_set(ipa, ipa_reg_endp_init_aggr_n_offset(ipa->version, ep), 0);
	ipa_reg_set(ipa, ipa_reg_endp_init_cfg_n_offset(ipa->version, ep), 0);
}

/* The AP consumer pipes are programmed once per modem boot, the way
 * CAF ipa2_setup_sys_pipe() -> ipa2_cfg_ep() does it, and never again
 * while traffic can flow. ipa_wan_quiet() used to rewrite STATUS, AGGR
 * and CFG of pipes 2 and 5 on every transmit and on INSTALL_FILTER; the
 * SoC resets (PS_HOLD) within ~100 ms of the first packet that lands on
 * pipe 5 after such a rewrite.
 *
 * wan_caf=1 (default): pipe 5 gets the CAF APPS_WAN_CONS values,
 * generic aggregation (6 KB, time 1, sw_eof) and status on. bam.c
 * parses the status-prefixed aggregated buffers.
 * wan_caf=0: pipe 5 aggregation and status off, as before, but still
 * written only once. Read at the first ipa_wan_path() of a modem boot,
 * so set it with insmod ... wan_caf=0.
 */
static bool ipa_wan_caf = true;
module_param_named(wan_caf, ipa_wan_caf, bool, 0644);
MODULE_PARM_DESC(wan_caf, "Program pipe 5 like CAF APPS_WAN_CONS (aggregation + status)");

static bool ipa_wan_cons_done;

/* 1 (default): keep pipe 4 STATUS/AGGR/CFG at 0 on every transmit, as
 * before. 0: leave them, e.g. to turn on pipe 4 status with reg_poke.
 * /sys/module/ipa/parameters/tx_quiet
 */
static bool ipa_tx_quiet = true;
module_param_named(tx_quiet, ipa_tx_quiet, bool, 0644);
MODULE_PARM_DESC(tx_quiet, "Clear pipe 4 STATUS/AGGR/CFG on every transmit");

/* Experiment: -1 (default) leaves pipe 4 in BASIC mode (filter, route,
 * header insertion). 0..19 puts pipe 4 in DMA mode to that pipe, which
 * skips all rule and header fetches. Applied on the next transmit.
 * /sys/module/ipa/parameters/tx_dma_dest
 */
static int ipa_tx_dma_dest = -1;
module_param_named(tx_dma_dest, ipa_tx_dma_dest, int, 0644);
MODULE_PARM_DESC(tx_dma_dest, "Pipe 4 DMA-mode destination pipe (-1 = BASIC)");

static u32 ipa_tx_mode_val(void)
{
	int dest = READ_ONCE(ipa_tx_dma_dest);

	if (dest < 0 || dest > 19)
		return 0;			/* IPA_BASIC */
	return 3u | ((u32)dest << 4);		/* IPA_DMA, DEST_PIPE_INDEX */
}

#define IPA_V2_WAN_CONS_HDR	0x002800c4	/* len 4, mux @1, pkt size @2 */
#define IPA_V2_WAN_CONS_HDR_EXT	0x0000000b	/* BE, total len/pad valid, inc pad */
#define IPA_V2_WAN_CONS_MDMASK	0xff000000
/* aggr_en 1, IPA_GENERIC, byte limit 6 KB, time limit 1, pkt limit 0,
 * sw_eof_active (bits 1:0, 4:2, 9:5, 14:10, 20:15, 21).
 */
#define IPA_V2_WAN_CONS_AGGR	(1u | (4u << 2) | (6u << 5) | (1u << 10) | (1u << 21))

static void ipa_wan_cons_setup(struct ipa *ipa, u32 wan_ep, u32 lan_ep,
			       bool have_lan)
{
	void __iomem *r = ipa->reg_virt;
	enum ipa_version v = ipa->version;
	bool caf = READ_ONCE(ipa_wan_caf);

	if (ipa_wan_cons_done)
		return;
	ipa_wan_cons_done = true;

	if (have_lan)
		ipa_wan_quiet(ipa, lan_ep);

	/* Consumer pipes with no ring on this phone: USB 0, test 1/15,
	 * DPL 10, decomp 12/14. The modem's route table 3 sends some
	 * traffic to pipe 0 (tethering). Without head-of-line drop one
	 * such packet stalls the whole IPA, downlink included. Downstream
	 * enables HOLB on USB_CONS for the same reason.
	 */
	{
		static const u8 unused_cons[] = { 0, 1, 10, 12, 14, 15 };
		u32 k;

		for (k = 0; k < ARRAY_SIZE(unused_cons); k++) {
			u32 n = unused_cons[k];

			iowrite32(0, r + ipa_reg_endp_init_hol_block_timer_n_offset(v, n));
			iowrite32(1, r + ipa_reg_endp_init_hol_block_en_n_offset(v, n));
		}
	}

	if (!caf) {
		ipa_wan_quiet(ipa, wan_ep);
	} else {
		/* Same order as ipa2_cfg_ep(), then ipa2_cfg_ep_status(). */
		iowrite32(IPA_V2_WAN_CONS_HDR,
			  r + ipa_reg_endp_init_hdr_n_offset(v, wan_ep));
		iowrite32(IPA_V2_WAN_CONS_HDR_EXT,
			  r + ipa_reg_endp_init_hdr_ext_n_offset(v, wan_ep));
		iowrite32(IPA_V2_WAN_CONS_AGGR,
			  r + ipa_reg_endp_init_aggr_n_offset(v, wan_ep));
		iowrite32(0, r + ipa_reg_endp_init_cfg_n_offset(v, wan_ep));
		iowrite32(IPA_V2_WAN_CONS_MDMASK,
			  r + ipa_reg_endp_init_hdr_metadata_mask_n_offset(v, wan_ep));
		iowrite32(1, r + ipa_reg_endp_status_n_offset(v, wan_ep));
	}
	dev_info(&ipa->pdev->dev,
		 "wan cons ep %u %s: hdr %08x ext %08x aggr %08x cfg %08x md %08x st %08x\n",
		 wan_ep, caf ? "caf" : "plain",
		 ioread32(r + ipa_reg_endp_init_hdr_n_offset(v, wan_ep)),
		 ioread32(r + ipa_reg_endp_init_hdr_ext_n_offset(v, wan_ep)),
		 ioread32(r + ipa_reg_endp_init_aggr_n_offset(v, wan_ep)),
		 ioread32(r + ipa_reg_endp_init_cfg_n_offset(v, wan_ep)),
		 ioread32(r + ipa_reg_endp_init_hdr_metadata_mask_n_offset(v, wan_ep)),
		 ioread32(r + ipa_reg_endp_status_n_offset(v, wan_ep)));
}

/* First transmit records itself here. ramoops survives the reset that
 * follows a bad filter fetch, and this write does not sleep.
 */
static u8 *ipa_live_snap;

static void ipa_live_note_at(u32 off, char tag, u32 a, u32 b, u32 c)
{
	u8 rec[16];

	if (!ipa_live_snap)
		return;
	rec[0] = 'I';
	rec[1] = 'P';
	rec[2] = 'A';
	rec[3] = tag;
	memcpy(rec + 4, &a, 4);
	memcpy(rec + 8, &b, 4);
	memcpy(rec + 12, &c, 4);
	memcpy(ipa_live_snap + off, rec, 16);
}

static void ipa_live_note(char tag, u32 a, u32 b, u32 c)
{
	ipa_live_note_at(0, tag, a, b, c);
}

/* Pipe 4's filter index is word 5 of each table. A zero word is a
 * system address of 0, and fetching it resets the SoC.
 */
static void ipa_flt_apply(struct ipa *ipa);
static void ipa_flt_commit(struct ipa *ipa);

void ipa_note_filter_sram(struct ipa *ipa)
{
	u32 v4 = 0, v6 = 0, bit = 0;
	char note[200];
	u32 i, n;

	if (!ipa || !ipa->mem_virt)
		return;
	if (!ipa_live_snap)
		ipa_live_snap = memremap(0xef07e000, 64, MEMREMAP_WB);
	ipa_flt_apply(ipa);
	memcpy(&bit, ipa->mem_virt + ipa->mem_offset + 0x288, 4);
	memcpy(&v4, ipa->mem_virt + ipa->mem_offset + 0x288 + 20, 4);
	memcpy(&v6, ipa->mem_virt + ipa->mem_offset + 0x2e8 + 20, 4);
	ipa_live_note_at(16, 'S', v4, v6, bit);
	n = scnprintf(note, sizeof(note), "flt");
	for (i = 0; i < 8; i++) {
		u32 word = 0;

		memcpy(&word, ipa->mem_virt + ipa->mem_offset + 0x288 + i * 4, 4);
		n += scnprintf(note + n, sizeof(note) - n, " %08x", word);
	}
	scnprintf(note + n, sizeof(note) - n, "\n");
	ipa_mark(note);
}

/* The power-on filter table is uninitialized. A BASIC lookup treats a
 * garbage word as a system address and the fetch resets the SoC.
 * Point every slot at a zero rule (a miss, so the default route is
 * pipe 5) and point pipe 4 at one rule that routes to pipe 9.
 */
struct ipa_flt_bufs {
	void *empty;
	dma_addr_t empty_dma;
	void *ul;
	dma_addr_t ul_dma;
	void *rt;
	dma_addr_t rt_dma;
	void *blob;
	dma_addr_t blob_dma;
	bool ready;
};

static struct ipa_flt_bufs ipa_fix;

/* Set once the modem has sent INSTALL_FILTER for this boot. From then on
 * the modem writes the pipe 4 filter (qcom,modem-cfg-emb-pipe-flt) and
 * its own pipes, and route index 7 is the AP downlink route that
 * ipa_wan_mux_register() installed. The AP must not rewrite the filter
 * tables or reload them with FILTER_INIT after that point. Doing so
 * replaced the modem's rules in the middle of bearer setup.
 */
static bool ipa_flt_modem_owned;
/* Set when FILTER_INIT and ROUTING_INIT have actually executed. */
static bool ipa_tables_loaded;

void ipa_flt_modem_take(void)
{
	WRITE_ONCE(ipa_flt_modem_owned, true);
}

static void ipa_flt_prepare(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	gfp_t gfp = in_atomic() ? GFP_ATOMIC : GFP_KERNEL;
	u32 rule, route;

	if (ipa_fix.ready || ipa->version > IPA_VERSION_2_6L)
		return;

	ipa_fix.empty = dma_alloc_coherent(dev, 64, &ipa_fix.empty_dma, gfp);
	ipa_fix.ul = dma_alloc_coherent(dev, 64, &ipa_fix.ul_dma, gfp);
	ipa_fix.rt = dma_alloc_coherent(dev, 64, &ipa_fix.rt_dma, gfp);
	ipa_fix.blob = dma_alloc_coherent(dev, 1024, &ipa_fix.blob_dma, gfp);
	if (!ipa_fix.empty || !ipa_fix.ul || !ipa_fix.rt || !ipa_fix.blob)
		return;
	memset(ipa_fix.empty, 0, 64);
	memset(ipa_fix.ul, 0, 64);
	memset(ipa_fix.rt, 0, 64);
	/* Qualcomm's match-all rule is OFFSET_MEQ32_0 (bit 2) with
	 * offset, mask, and value 0. en_rule 0 is only the end of the list,
	 * so the previous rule never matched and the uplink took the
	 * default route back onto pipe 5.
	 */
	rule = BIT(2);
	rule |= 7u << 21;
	rule |= 1u << 26;
	memcpy(ipa_fix.ul, &rule, 4);
	((u8 *)ipa_fix.ul)[4] = 0;
	/* AP route rule: match-all (en_rule 0), destination pipe 5, no
	 * header (hdr_offset 0, system 0). bam_rx_deliver() takes raw IPv6.
	 * The old rule here was pipe 9 with system=1 and hdr_offset 0. The
	 * ramoops marks show it in route slot 7 before every reset, right
	 * after the first downlink (an MLD query whose reply is uplink).
	 */
	route = 5u << 16;
	memcpy(ipa_fix.rt, &route, 4);
	ipa_fix.ready = true;
	dev_info(dev, "flt empty %08x ul %08x rt %08x\n",
		 lower_32_bits(ipa_fix.empty_dma),
		 lower_32_bits(ipa_fix.ul_dma),
		 lower_32_bits(ipa_fix.rt_dma));
}

static void ipa_flt_apply(struct ipa *ipa)
{
	u32 empty, ul, rt, i;
	u32 bitmap = 0x001fffffu;
	void *base;

	/* Once the modem owns the tables, the AP only gets to load them if
	 * they have never been loaded this boot (INSTALL_FILTER can arrive
	 * before the netdev opens).
	 */
	if (!ipa->mem_virt ||
	    (READ_ONCE(ipa_flt_modem_owned) && READ_ONCE(ipa_tables_loaded)))
		return;
	ipa_flt_prepare(ipa);
	if (!ipa_fix.ready)
		return;

	empty = lower_32_bits(ipa_fix.empty_dma);
	ul = lower_32_bits(ipa_fix.ul_dma);
	rt = lower_32_bits(ipa_fix.rt_dma);
	base = ipa->mem_virt + ipa->mem_offset;
	for (i = 0; i < 2; i++) {
		u32 off = i ? 0x2e8 : 0x288;
		u32 n;

		memcpy(base + off, &bitmap, 4);
		/* Word 0 is the bitmap. Word 1 is the global filter.
		 * Pipe i is at byte offset 8 + i*4, so pipe 4 is word 6.
		 */
		for (n = 0; n <= 20; n++) {
			u32 ptr = (n == 5) ? ul : empty;

			/* Word 6 is pipe 4. Once INSTALL_FILTER arrived it
			 * holds the modem's uplink rules (ipa_flt_program).
			 */
			if (n == 5 && READ_ONCE(ipa_flt_modem_owned))
				continue;
			/* Slot n (n >= 1) is pipe n - 1. Pipes 6 and up
			 * belong to the modem, which writes its own
			 * (downlink) filters there after it boots. This
			 * runs after the modem is up, so leave them alone;
			 * downstream only writes them at init. Clobbering
			 * pipe 6 sent the downlink back to the modem.
			 */
			if (n >= 7)
				continue;

			memcpy(base + off + 4 + n * 4, &ptr, 4);
		}
	}
	/* AP route indices 7..14 (modem owns 0..6 on v2.6L). Nothing
	 * else initializes them: ipa_table_setup() and
	 * ipa_wan_mux_register() go through the dmaengine command path,
	 * which bam_trans_commit() completes without posting, so these
	 * slots held power-on garbage. Point all of them at the pipe 5
	 * rule. Index 7 used to get a pipe 9 rule with system=1 and
	 * hdr_offset 0, a header fetch from a table never set up.
	 */
	for (i = 7; i < 15; i++) {
		memcpy(base + 0x348 + i * 4, &rt, 4);
		memcpy(base + 0x388 + i * 4, &rt, 4);
	}
	wmb();
	if (ipa->reg_virt)
		iowrite32(0x1111, ipa->reg_virt + 0x90);
	ipa_flt_commit(ipa);
}

/* FILTER_INIT and ROUTING_INIT are what load these tables into the
 * lookup cache. A CPU store changes SRAM and leaves the cache on the
 * default route, so the uplink comes back on pipe 5.
 */
static void ipa_tables_reload(struct ipa *ipa);

static void ipa_flt_commit(struct ipa *ipa)
{
	if (in_atomic() || !ipa_fix.blob ||
	    (READ_ONCE(ipa_flt_modem_owned) && READ_ONCE(ipa_tables_loaded)))
		return;
	ipa_tables_reload(ipa);
}

/* Debug: /sys/module/ipa/parameters/sram_poke
 *   write "OFF VAL" (hex) - store VAL at IPA SRAM offset OFF (relative
 *   to mem_offset, filter/route area 0x288..0x3c7 only), then reload
 *   both filter and both route tables with FILTER_INIT/ROUTING_INIT.
 *   read - filter v4 / route v4 / route v6 words and the AP rule buffers.
 * Ignores the modem-owned flag on purpose: it is for experiments.
 */
static struct ipa *ipa_dbg;

static int ipa_sram_poke_set(const char *val, const struct kernel_param *kp)
{
	struct ipa *ipa = ipa_dbg;
	u32 off, word;

	if (!ipa || !ipa->mem_virt || !ipa_fix.blob)
		return -ENODEV;
	if (sscanf(val, "%x %x", &off, &word) != 2)
		return -EINVAL;
	if (off < 0x288 || off + 4 > 0x3c8 || (off & 3))
		return -ERANGE;
	memcpy(ipa->mem_virt + ipa->mem_offset + off, &word, 4);
	wmb();
	dev_info(&ipa->pdev->dev, "sram poke %03x = %08x\n", off, word);
	ipa_tables_reload(ipa);
	return 0;
}

static int ipa_sram_poke_get(char *buf, const struct kernel_param *kp)
{
	struct ipa *ipa = ipa_dbg;
	int n = 0;
	u32 i, w;

	if (!ipa || !ipa->mem_virt)
		return sysfs_emit(buf, "no ipa\n");
	n += sysfs_emit_at(buf, n, "empty %08x ul %08x rt %08x\nflt4",
			   lower_32_bits(ipa_fix.empty_dma),
			   lower_32_bits(ipa_fix.ul_dma),
			   lower_32_bits(ipa_fix.rt_dma));
	for (i = 0; i < 0x58; i += 4) {
		memcpy(&w, ipa->mem_virt + ipa->mem_offset + 0x288 + i, 4);
		n += sysfs_emit_at(buf, n, " %08x", w);
	}
	n += sysfs_emit_at(buf, n, "\nrt4 ");
	for (i = 0; i < 0x3c; i += 4) {
		memcpy(&w, ipa->mem_virt + ipa->mem_offset + 0x348 + i, 4);
		n += sysfs_emit_at(buf, n, " %08x", w);
	}
	n += sysfs_emit_at(buf, n, "\nrt6 ");
	for (i = 0; i < 0x3c; i += 4) {
		memcpy(&w, ipa->mem_virt + ipa->mem_offset + 0x388 + i, 4);
		n += sysfs_emit_at(buf, n, " %08x", w);
	}
	n += sysfs_emit_at(buf, n, "\n");
	return n;
}

/* Debug: /sys/module/ipa/parameters/reg_poke
 *   write "OFF VAL" (hex) - write VAL to IPA register OFF (0x40..0x5ff).
 *   read - FILTER (0x48), ROUTE (0x44), and ENDP_INIT_ROUTE_n for 0..9.
 */
static int ipa_reg_poke_set(const char *val, const struct kernel_param *kp)
{
	struct ipa *ipa = ipa_dbg;
	u32 off, word;

	if (!ipa || !ipa->reg_virt)
		return -ENODEV;
	if (sscanf(val, "%x %x", &off, &word) != 2)
		return -EINVAL;
	if (off < 0x40 || off > 0x5fc || (off & 3))
		return -ERANGE;
	iowrite32(word, ipa->reg_virt + off);
	dev_info(&ipa->pdev->dev, "reg poke %03x = %08x (now %08x)\n",
		 off, word, ioread32(ipa->reg_virt + off));
	return 0;
}

static int ipa_reg_poke_get(char *buf, const struct kernel_param *kp)
{
	struct ipa *ipa = ipa_dbg;
	int n = 0;
	u32 i;

	if (!ipa || !ipa->reg_virt)
		return sysfs_emit(buf, "no ipa\n");
	n += sysfs_emit_at(buf, n, "filter %08x route %08x ep_route",
			   ioread32(ipa->reg_virt + 0x48),
			   ioread32(ipa->reg_virt + 0x44));
	for (i = 0; i < 10; i++)
		n += sysfs_emit_at(buf, n, " %u:%x", i,
				   ioread32(ipa->reg_virt + 0x370 + 4 * i));
	n += sysfs_emit_at(buf, n, "\n");
	return n;
}

static const struct kernel_param_ops ipa_reg_poke_ops = {
	.set = ipa_reg_poke_set,
	.get = ipa_reg_poke_get,
};
module_param_cb(reg_poke, &ipa_reg_poke_ops, NULL, 0644);
MODULE_PARM_DESC(reg_poke, "Debug: \"OFF VAL\" hex, write an IPA register");

static const struct kernel_param_ops ipa_sram_poke_ops = {
	.set = ipa_sram_poke_set,
	.get = ipa_sram_poke_get,
};
module_param_cb(sram_poke, &ipa_sram_poke_ops, NULL, 0644);
MODULE_PARM_DESC(sram_poke, "Debug: \"OFF VAL\" hex, set an IPA SRAM table word and reload");

/* IPA v2.6L keeps the AP header table in system memory: downstream
 * _ipa_sram_settings_read_v2_6L() sets hdr_tbl_lcl = 0, route rules get
 * system = 1, and the ROUTE register's DEF_HDR_TABLE bit (set here too,
 * 0x000a004a) selects that system table. The table base is loaded with
 * IPA_HDR_INIT_SYSTEM (opcode 10). This driver never sent it, so the
 * default route and every system-header rule fetched a header from an
 * unset base, and the SoC reset on the first BASIC-mode packet.
 *
 * The table is zeroed and kept for the module's life. Offset 0 holds a
 * QMAP mux-1 template for the default route (DEF_HDR_OFST 0) to pipe 5.
 */
#define IPA_HDR_SYS_SIZE	0x800	/* IPA_MEM_v2_6L_RAM_HDR_SIZE_DDR */
#define IPA_CMD_HDR_INIT_SYSTEM	10

static void *ipa_hdr_sys;
static dma_addr_t ipa_hdr_sys_dma;

static int ipa_hdr_sys_init(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	__le32 *cmd;
	u8 *hdr;
	int ret;

	if (!ipa_fix.blob)
		return -ENODEV;
	if (!ipa_hdr_sys) {
		ipa_hdr_sys = dma_alloc_coherent(dev, IPA_HDR_SYS_SIZE,
						 &ipa_hdr_sys_dma, GFP_KERNEL);
		if (!ipa_hdr_sys)
			return -ENOMEM;
		memset(ipa_hdr_sys, 0, IPA_HDR_SYS_SIZE);
		hdr = ipa_hdr_sys;
		hdr[1] = 1;		/* QMAP mux id 1 */
	}
	/* struct ipa_hdr_init_system: u32 address, u32 reserved */
	cmd = (void *)((u8 *)ipa_fix.blob + 0x1c0);
	cmd[0] = cpu_to_le32(lower_32_bits(ipa_hdr_sys_dma));
	cmd[1] = 0;
	wmb();
	ret = bam_post_immediate(&ipa->dma_subsys, IPA_CMD_HDR_INIT_SYSTEM,
				 ipa_fix.blob_dma + 0x1c0);
	if (ret)
		dev_err(dev, "HDR_INIT_SYSTEM failed %d\n", ret);
	else
		dev_info(dev, "system header table at %pad\n", &ipa_hdr_sys_dma);
	return ret;
}

static void ipa_tables_reload(struct ipa *ipa)
{
	struct {
		__le32 addr;
		__le32 flags;
	} *cmd;
	u8 *blob = ipa_fix.blob;
	u32 dma = lower_32_bits(ipa_fix.blob_dma);
	/* FILTER_INIT takes the SRAM address including the restricted
	 * bytes, like every other local address (ipa_cmd.c adds
	 * mem_offset). Without it the copy lands mem_offset bytes low.
	 */
	u32 v4 = ipa->mem_offset + 0x288;
	u32 v6 = ipa->mem_offset + 0x2e8;
	u32 r4 = ipa->mem_offset + 0x348;
	u32 r6 = ipa->mem_offset + 0x388;

	if (!blob)
		return;
	memcpy(blob + 0x000, ipa->mem_virt + v4, 0x58);
	memcpy(blob + 0x080, ipa->mem_virt + v6, 0x58);
	memcpy(blob + 0x100, ipa->mem_virt + r4, 0x3c);
	memcpy(blob + 0x140, ipa->mem_virt + r6, 0x3c);
	cmd = (void *)(blob + 0x180);
	cmd[0].addr = cpu_to_le32(dma + 0x000);
	cmd[0].flags = cpu_to_le32(0x58u | (v4 << 12));
	cmd[1].addr = cpu_to_le32(dma + 0x080);
	cmd[1].flags = cpu_to_le32(0x58u | (v6 << 16));
	cmd[2].addr = cpu_to_le32(dma + 0x100);
	cmd[2].flags = cpu_to_le32(0x3cu | (r4 << 12));
	cmd[3].addr = cpu_to_le32(dma + 0x140);
	cmd[3].flags = cpu_to_le32(0x3cu | (r6 << 16));
	wmb();
	/* Only before the modem's INSTALL_FILTER. After that the modem
	 * owns the filters, and these reloads would replace its rules.
	 */
	{
		int r3, r4, r7, r8;

		ipa_hdr_sys_init(ipa);

		r3 = bam_post_immediate(&ipa->dma_subsys, 0x3, ipa_fix.blob_dma + 0x180);
		r4 = bam_post_immediate(&ipa->dma_subsys, 0x4, ipa_fix.blob_dma + 0x188);
		r7 = bam_post_immediate(&ipa->dma_subsys, 0x7, ipa_fix.blob_dma + 0x190);
		r8 = bam_post_immediate(&ipa->dma_subsys, 0x8, ipa_fix.blob_dma + 0x198);
		if (r3 || r4 || r7 || r8) {
			dev_err(&ipa->pdev->dev,
				"table load failed: flt4 %d flt6 %d rt4 %d rt6 %d\n",
				r3, r4, r7, r8);
		} else {
			WRITE_ONCE(ipa_tables_loaded, true);
			dev_info(&ipa->pdev->dev, "filter and route tables loaded\n");
		}
	}
}

/* A miss follows the default route. Modem pipe 6's downlink misses,
 * so the default stays the WAN consumer. Pipe 4 is BASIC, with the
 * 4-byte QMAP header and metadata at offset 0. The modem writes the
 * uplink filter itself. DMA mode to pipe 9 makes it assert
 * ipa_dl_prdcr_status_gen_proc.
 */
void ipa_wan_path(struct ipa *ipa)
{
	struct ipa_endpoint *wan, *tx, *lan;
	u32 hdr;
	u32 mode;
	u32 ep;

	if (!ipa || ipa->version > IPA_VERSION_2_6L || !ipa->reg_virt)
		return;
	wan = ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX];
	tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	lan = ipa->name_map[IPA_ENDPOINT_AP_LAN_RX];
	/* ROUTE is global. Rewrite it only when the default pipe moved. */
	if (wan && ((ioread32(ipa->reg_virt + ipa_reg_route_offset(ipa->version))
		     >> 1) & 0x1f) != wan->endpoint_id)
		ipa_endpoint_default_route_set(ipa, wan->endpoint_id);
	/* Once per modem boot, not on every call. */
	if (wan)
		ipa_wan_cons_setup(ipa, wan->endpoint_id,
				   lan ? lan->endpoint_id : 0, lan != NULL);
	if (!tx)
		return;
	ep = tx->endpoint_id;
	if (READ_ONCE(ipa_tx_quiet))
		ipa_wan_quiet(ipa, ep);
	hdr = ipa_header_size_encoded(ipa->version, 4);
	hdr |= HDR_OFST_METADATA_VALID_FMASK;
	hdr |= ipa_metadata_offset_encoded(ipa->version, 0);
	ipa_reg_set(ipa, ipa_reg_endp_init_hdr_n_offset(ipa->version, ep), hdr);
	ipa_reg_set(ipa, ipa_reg_endp_init_mode_n_offset(ipa->version, ep),
		    ipa_tx_mode_val());
	/* ENDP_INIT_ROUTE_n: downstream ipa2_cfg_ep_route() always uses
	 * v4_apps_rt_index_lo (7) for AP producers. 0 is a modem table.
	 */
	ipa_reg_set(ipa, 0x370 + 4 * ep, 7);
	mode = ioread32(ipa->reg_virt +
			ipa_reg_endp_init_mode_n_offset(ipa->version, ep));
	hdr = ioread32(ipa->reg_virt +
		       ipa_reg_endp_init_hdr_n_offset(ipa->version, ep));
	dev_dbg(&ipa->pdev->dev, "wan path def %u tx mode %08x hdr %08x\n",
		wan ? wan->endpoint_id : 0, mode, hdr);
	if (!ipa_live_snap)
		ipa_live_snap = memremap(0xef07e000, 64, MEMREMAP_WB);
	ipa_flt_apply(ipa);
}

/* Route index word with bit 0 set is a byte offset of a local rule.
 * The rule header is the v2 layout: pipe in bits 20:16.
 */
static void ipa_log_route_slots(struct ipa *ipa, const char *name, u32 base)
{
	struct device *dev = &ipa->pdev->dev;
	u32 i;

	if (!ipa->mem_virt)
		return;
	for (i = 0; i < 5; i++) {
		u32 word = 0, hdr = 0, off;

		memcpy(&word, ipa->mem_virt + ipa->mem_offset + base + i * 4, 4);
		if (!(word & 1)) {
			dev_info(dev, "%s[%u] %08x system\n", name, i, word);
			continue;
		}
		off = word & ~3u;
		if (ipa->mem_offset + off + 4 <= ipa->mem_size)
			memcpy(&hdr, ipa->mem_virt + ipa->mem_offset + off, 4);
		dev_info(dev,
			 "%s[%u] %08x off %04x rule %08x pipe %u en %04x\n",
			 name, i, word, off, hdr,
			 (hdr >> 16) & 0x1f, hdr & 0xffff);
	}
}

static void ipa_pdn_tables(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	u32 zero = lower_32_bits(ipa->table_addr);
	u32 __iomem *flt;
	u32 before, i;

	if (!ipa->mem_virt || !ipa->table_addr)
		return;
	if (!ipa_ul_rule_virt) {
		ipa_ul_rule_virt = dma_alloc_coherent(dev, 8, &ipa_ul_rule_dma,
						      GFP_KERNEL);
		if (!ipa_ul_rule_virt)
			return;
		((__le32 *)ipa_ul_rule_virt)[0] =
			cpu_to_le32((7u << 21) | (1u << 26));
		((__le32 *)ipa_ul_rule_virt)[1] = 0;
	}
	flt = ipa->mem_virt + ipa->mem_offset + 0x288;
	before = flt[0];
	for (i = 0; i < 22; i++) {
		u32 val = i == 0 ? 0x1fffffu : zero;

		/* Slot 0 is the bitmap. Endpoint 4 is slot 5. */
		if (i == 5)
			val = lower_32_bits(ipa_ul_rule_dma);
		ipa_sram_writel(ipa, 0x288 + i * 4, val);
		ipa_sram_writel(ipa, 0x2e8 + i * 4, val);
	}
	ipa_sram_writel(ipa, 0x348 + 7 * 4, 9u << 16);
	ipa_sram_writel(ipa, 0x388 + 7 * 4, 9u << 16);
	dev_info(dev, "flt4 %08x -> %08x ep4 %08x rt7 %08x\n",
		 before, 0x1fffffu, lower_32_bits(ipa_ul_rule_dma), 9u << 16);
}

/** ipa_open() - Opens the modem network interface */
static int ipa_open(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	dev = &ipa->pdev->dev;
	ipa_dbg = ipa;
	ret = pm_runtime_get_sync(dev);
	if (ret < 0)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
	if (ret)
		goto err_power_put;

	ret = ipa_endpoint_enable_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);
	if (ret)
		goto err_disable_tx;

	/* A miss from modem pipe 6 was delivered to the LAN consumer,
	 * which is also the command DMA pipe, and the SoC reset.
	 * Misses now land on the WAN consumer. Uplink is filtered.
	 */
	if (ipa->version <= IPA_VERSION_2_6L)
		ipa_wan_path(ipa);
	if (ipa->version <= IPA_VERSION_2_6L) {
		ipa_log_route_slots(ipa, "v4", 0x348);
		ipa_log_route_slots(ipa, "v6", 0x388);
		ipa_mark_routes_dev(netdev);
	}

	ipa_qmi_filter_pipe_opened(ipa);

	netif_start_queue(netdev);

	/* Stock holds the IPA clock for the life of the WAN pipe.
	 * Dropping it 500 ms after open leaves the modem's first
	 * downlink hitting a gated block.
	 */
	if (ipa->version <= IPA_VERSION_2_6L) {
		bam_rx_open(&ipa->dma_subsys, netdev);
		return 0;
	}

	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	return 0;

err_disable_tx:
	ipa_endpoint_disable_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
err_power_put:
	pm_runtime_put_noidle(dev);

	return ret;
}

/** ipa_stop() - Stops the modem network interface. */
static int ipa_stop(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;
	struct device *dev;
	int ret;

	dev = &ipa->pdev->dev;
	if (ipa->version > IPA_VERSION_2_6L) {
		ret = pm_runtime_get_sync(dev);
		if (ret < 0)
			goto out_power_put;
	}

	netif_stop_queue(netdev);
	ipa_qmi_filter_pipe_closed(ipa);

	if (ipa->version <= IPA_VERSION_2_6L &&
	    ipa->name_map[IPA_ENDPOINT_AP_LAN_RX])
		ipa_endpoint_default_route_set(ipa,
			ipa->name_map[IPA_ENDPOINT_AP_LAN_RX]->endpoint_id);

	if (ipa->version <= IPA_VERSION_2_6L)
		bam_rx_stop(&ipa->dma_subsys);

	ipa_endpoint_disable_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);
	ipa_endpoint_disable_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
out_power_put:
	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	return 0;
}

/** ipa_start_xmit() - Transmits an skb.
 * @skb: skb to be transmitted
 * @dev: network device
 *
 * Return codes:
 * NETDEV_TX_OK: Success
 * NETDEV_TX_BUSY: Error while transmitting the skb. Try again later
 */
static netdev_tx_t
ipa_start_xmit(struct sk_buff *skb, struct net_device *netdev)
{
	struct net_device_stats *stats = &netdev->stats;
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa_endpoint *endpoint;
	struct ipa *ipa = priv->ipa;
	u32 skb_len = skb->len;
	struct device *dev;
	int ret;

	if (!skb_len)
		goto err_drop_skb;

	endpoint = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	/* Raw IPv6 on rmnet_ipa0 is neighbor discovery for that device.
	 * Wrapping it and sending it before a bearer exists resets the modem.
	 * Accept an already-built QMAP frame even if the protocol was left
	 * as IPv6. Drop anything else.
	 */
	if (endpoint->data->qmap && skb->protocol != htons(ETH_P_MAP)) {
		if (skb_len >= 4 && skb->data[0] == 0 && skb->data[1] == 1)
			skb->protocol = htons(ETH_P_MAP);
		else
			goto err_drop_skb;
	}

	/* The hardware must be powered for us to transmit.
	 * pm_runtime_get() returns 0 when the device is already
	 * active. ipa_open holds that reference, so a check for
	 * ret < 1 reported every packet busy and nothing was sent.
	 */
	dev = &ipa->pdev->dev;
	ret = pm_runtime_get(dev);
	if (ret < 0 && ret != -EINPROGRESS) {
		ipa_power_modem_queue_active(ipa);
		pm_runtime_put_noidle(dev);
		goto err_drop_skb;
	}
	if (ret == -EINPROGRESS) {
		ipa_power_modem_queue_stop(ipa);
		pm_runtime_put_noidle(dev);
		return NETDEV_TX_BUSY;
	}

	ipa_power_modem_queue_active(ipa);

	/* The bearer setup rewrites these after the open-time clear.
	 * The modem asserts if a packet leaves while checksum or
	 * aggregation status is enabled. Put them back first.
	 */
	if (ipa->version <= IPA_VERSION_2_6L && ipa->reg_virt) {
		static bool logged;
		u32 ep = endpoint->endpoint_id;
		u32 st, ag, cf, mode;

		st = ioread32(ipa->reg_virt +
			      ipa_reg_endp_status_n_offset(ipa->version, ep));
		ag = ioread32(ipa->reg_virt +
			      ipa_reg_endp_init_aggr_n_offset(ipa->version, ep));
		cf = ioread32(ipa->reg_virt +
			      ipa_reg_endp_init_cfg_n_offset(ipa->version, ep));
		mode = ioread32(ipa->reg_virt +
				ipa_reg_endp_init_mode_n_offset(ipa->version, ep));
		if (!logged) {
			dev_info(dev, "tx regs ep %u st %08x ag %08x cf %08x mode %08x\n",
				 ep, st, ag, cf, mode);
			logged = true;
		}
		ipa_wan_path(ipa);
	}

	dev_info(&ipa->pdev->dev, "tx enter proto %04x len %u\n",
		 ntohs(skb->protocol), skb_len);
	if (ipa->version <= IPA_VERSION_2_6L)
		ipa_flt_apply(ipa);

	ret = ipa_endpoint_skb_tx(endpoint, skb);

	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);

	if (ret) {
		dev_info(&ipa->pdev->dev, "tx result %d len %u\n", ret, skb_len);
		/* No transaction available yet. Anything else must not be
		 * retried: a retry would submit on a pipe that still needs
		 * a reset.
		 */
		if (ret == -EBUSY)
			return NETDEV_TX_BUSY;
		goto err_drop_skb;
	}

	stats->tx_packets++;
	stats->tx_bytes += skb_len;

	return NETDEV_TX_OK;

err_drop_skb:
	dev_kfree_skb_any(skb);
	stats->tx_dropped++;

	return NETDEV_TX_OK;
}

void ipa_modem_skb_rx(struct net_device *netdev, struct sk_buff *skb)
{
	struct net_device_stats *stats = &netdev->stats;

	if (skb) {
		skb->dev = netdev;
		skb->protocol = htons(ETH_P_MAP);
		stats->rx_packets++;
		stats->rx_bytes += skb->len;

		/* The v2.6L RX path runs from a delayed work, not NAPI. */
		(void)netif_rx(skb);
	} else {
		stats->rx_dropped++;
	}
}

static const struct net_device_ops ipa_modem_ops = {
	.ndo_open	= ipa_open,
	.ndo_stop	= ipa_stop,
	.ndo_start_xmit	= ipa_start_xmit,
};

/** ipa_modem_netdev_setup() - netdev setup function for the modem */
static void ipa_modem_netdev_setup(struct net_device *netdev)
{
	netdev->netdev_ops = &ipa_modem_ops;
	ether_setup(netdev);
	/* No header ops (override value set by ether_setup()) */
	netdev->header_ops = NULL;
	netdev->type = ARPHRD_RAWIP;
	netdev->hard_header_len = 0;
	netdev->max_mtu = IPA_MTU;
	netdev->mtu = netdev->max_mtu;
	netdev->addr_len = 0;
	netdev->flags &= ~(IFF_BROADCAST | IFF_MULTICAST);
	/* The endpoint is configured for QMAP */
	netdev->needed_headroom = sizeof(struct rmnet_map_header);
	netdev->needed_tailroom = IPA_NETDEV_TAILROOM;
	netdev->watchdog_timeo = IPA_NETDEV_TIMEOUT * HZ;
	netdev->hw_features = NETIF_F_SG;
}

/** ipa_modem_suspend() - suspend callback
 * @netdev:	Network device
 *
 * Suspend the modem's endpoints.
 */
void ipa_modem_suspend(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;

	if (!(netdev->flags & IFF_UP))
		return;

	ipa_endpoint_suspend_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);
	ipa_endpoint_suspend_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
}

/**
 * ipa_modem_wake_queue_work() - enable modem netdev queue
 * @work:	Work structure
 *
 * Re-enable transmit on the modem network device.  This is called
 * in (power management) work queue context, scheduled when resuming
 * the modem.  We can't enable the queue directly in ipa_modem_resume()
 * because transmits restart the instant the queue is awakened; but the
 * device power state won't be ACTIVE until *after* ipa_modem_resume()
 * returns.
 */
static void ipa_modem_wake_queue_work(struct work_struct *work)
{
	struct ipa_priv *priv = container_of(work, struct ipa_priv, work);

	ipa_power_modem_queue_wake(priv->ipa);
}

/** ipa_modem_resume() - resume callback for runtime_pm
 * @dev: pointer to device
 *
 * Resume the modem's endpoints.
 */
void ipa_modem_resume(struct net_device *netdev)
{
	struct ipa_priv *priv = netdev_priv(netdev);
	struct ipa *ipa = priv->ipa;

	if (!(netdev->flags & IFF_UP))
		return;

	ipa_endpoint_resume_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]);
	ipa_endpoint_resume_one(ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]);

	/* Arrange for the TX queue to be restarted */
	(void)queue_pm_work(&priv->work);
}

int ipa_modem_start(struct ipa *ipa)
{
	enum ipa_modem_state state;
	struct net_device *netdev;
	struct ipa_priv *priv;
	int ret;

	/* Only attempt to start the modem if it's stopped */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_STOPPED,
			       IPA_MODEM_STATE_STARTING);

	/* Silently ignore attempts when running, or when changing state */
	if (state != IPA_MODEM_STATE_STOPPED)
		return 0;

	netdev = alloc_netdev(sizeof(struct ipa_priv), IPA_NETDEV_NAME,
			      NET_NAME_UNKNOWN, ipa_modem_netdev_setup);
	if (!netdev) {
		ret = -ENOMEM;
		goto out_set_state;
	}

	SET_NETDEV_DEV(netdev, &ipa->pdev->dev);
	priv = netdev_priv(netdev);
	priv->ipa = ipa;
	INIT_WORK(&priv->work, ipa_modem_wake_queue_work);
	ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]->netdev = netdev;
	ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]->netdev = netdev;
	ipa->modem_netdev = netdev;

	ret = register_netdev(netdev);
	if (ret) {
		ipa->modem_netdev = NULL;
		ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]->netdev = NULL;
		ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]->netdev = NULL;
		free_netdev(netdev);
	}

out_set_state:
	if (ret)
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	else
		atomic_set(&ipa->modem_state, IPA_MODEM_STATE_RUNNING);
	smp_mb__after_atomic();

	return ret;
}

int ipa_modem_stop(struct ipa *ipa)
{
	struct net_device *netdev = ipa->modem_netdev;
	enum ipa_modem_state state;

	/* Only attempt to stop the modem if it's running */
	state = atomic_cmpxchg(&ipa->modem_state, IPA_MODEM_STATE_RUNNING,
			       IPA_MODEM_STATE_STOPPING);

	/* Silently ignore attempts when already stopped */
	if (state == IPA_MODEM_STATE_STOPPED)
		return 0;

	/* If we're somewhere between stopped and starting, we're busy */
	if (state != IPA_MODEM_STATE_RUNNING)
		return -EBUSY;

	/* Prevent the modem from triggering a call to ipa_setup() */
	ipa_smp2p_disable(ipa);

	/* Clean up the netdev and endpoints if it was started */
	if (netdev) {
		struct ipa_priv *priv = netdev_priv(netdev);

		cancel_work_sync(&priv->work);
		/* If it was opened, stop it first */
		if (netdev->flags & IFF_UP)
			(void)ipa_stop(netdev);
		unregister_netdev(netdev);
		ipa->modem_netdev = NULL;
		ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]->netdev = NULL;
		ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX]->netdev = NULL;
		free_netdev(netdev);
	}

	atomic_set(&ipa->modem_state, IPA_MODEM_STATE_STOPPED);
	smp_mb__after_atomic();

	return 0;
}

/* Treat a "clean" modem stop the same as a crash */
static void ipa_modem_crashed(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	int ret;

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		dev_err(dev, "error %d getting power to handle crash\n", ret);
		goto out_power_put;
	}

	ipa_endpoint_modem_pause_all(ipa, true);

	ipa_endpoint_modem_hol_block_clear_all(ipa);

	/* v2.6L has no GSI command channel for these resets. Trying
	 * them returns EBUSY and the modem then boots with a stale
	 * BAM offset.
	 */
	if (ipa->version > IPA_VERSION_2_6L) {
		ipa_table_reset(ipa, true);

		ret = ipa_table_hash_flush(ipa);
		if (ret)
			dev_err(dev, "error %d flushing hash caches\n", ret);

		ret = ipa_endpoint_modem_exception_reset_all(ipa);
		if (ret)
			dev_err(dev, "error %d resetting exception endpoint\n",
				ret);
	}

	ipa_endpoint_modem_pause_all(ipa, false);

	ret = ipa_modem_stop(ipa);
	if (ret)
		dev_err(dev, "error %d stopping modem\n", ret);

	/* Now prepare for the next modem boot */
	ret = ipa_mem_zero_modem(ipa);
	if (ret)
		dev_err(dev, "error %d zeroing modem memory regions\n", ret);

out_power_put:
	pm_runtime_mark_last_busy(dev);
	(void)pm_runtime_put_autosuspend(dev);
}

static int ipa_modem_notify(struct notifier_block *nb, unsigned long action,
			    void *data)
{
	struct ipa *ipa = container_of(nb, struct ipa, nb);
	struct qcom_ssr_notify_data *notify_data = data;
	struct device *dev = &ipa->pdev->dev;

	switch (action) {
	case QCOM_SSR_BEFORE_POWERUP:
		dev_info(dev, "received modem starting event\n");
		/* Drop the running flag before the generation bump, so an
		 * INIT aimed at the previous modem is not sent again.
		 */
		ipa_qmi_modem_power(ipa, false);
		/* A new modem boot sends INSTALL_FILTER again. */
		WRITE_ONCE(ipa_flt_modem_owned, false);
		ipa_wan_cons_done = false;
		WRITE_ONCE(ipa_tables_loaded, false);
		if (ipa->version <= IPA_VERSION_2_6L)
			bam_prepare_modem_boot(&ipa->dma_subsys);
		ipa_uc_power(ipa);
		ipa_smp2p_notify_reset(ipa);
		break;

	case QCOM_SSR_AFTER_POWERUP:
		dev_info(dev, "received modem running event\n");
		ipa_qmi_modem_power(ipa, true);
		break;

	case QCOM_SSR_BEFORE_SHUTDOWN:
		dev_info(dev, "received modem %s event\n",
			 notify_data->crashed ? "crashed" : "stopping");
		ipa_qmi_modem_power(ipa, false);
		if (ipa->setup_complete)
			ipa_modem_crashed(ipa);
		break;

	case QCOM_SSR_AFTER_SHUTDOWN:
		dev_info(dev, "received modem offline event\n");
		break;

	default:
		dev_err(dev, "received unrecognized event %lu\n", action);
		break;
	}

	return NOTIFY_OK;
}

int ipa_modem_init(struct ipa *ipa, bool modem_init)
{
	return ipa_smp2p_init(ipa, modem_init);
}

void ipa_modem_exit(struct ipa *ipa)
{
	ipa_smp2p_exit(ipa);
}

int ipa_modem_config(struct ipa *ipa)
{
	void *notifier;

	ipa->nb.notifier_call = ipa_modem_notify;

	notifier = qcom_register_ssr_notifier("mpss", &ipa->nb);
	if (IS_ERR(notifier))
		return PTR_ERR(notifier);

	ipa->notifier = notifier;

	return 0;
}

void ipa_modem_deconfig(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	int ret;

	ret = qcom_unregister_ssr_notifier(ipa->notifier, &ipa->nb);
	if (ret)
		dev_err(dev, "error %d unregistering notifier", ret);

	ipa->notifier = NULL;
	memset(&ipa->nb, 0, sizeof(ipa->nb));
}
