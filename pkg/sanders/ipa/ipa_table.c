// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2012-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2018-2021 Linaro Ltd.
 */

#include <linux/types.h>
#include <linux/kernel.h>
#include <linux/bits.h>
#include <linux/bitops.h>
#include <linux/module.h>
#include <linux/bitfield.h>
#include <linux/io.h>
#include <linux/build_bug.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/string.h>
#include <linux/pm_runtime.h>

#include "ipa.h"
#include "ipa_version.h"
#include "ipa_endpoint.h"
#include "ipa_table.h"
#include "ipa_reg.h"
#include "ipa_mem.h"
#include "ipa_cmd.h"
#include "ipa_dma.h"
#include "ipa_trans.h"

/**
 * DOC: IPA Filter and Route Tables
 *
 * The IPA has tables defined in its local (IPA-resident) memory that define
 * filter and routing rules.  An entry in either of these tables is a little
 * endian 64-bit "slot" that holds the address of a rule definition.  (The
 * size of these slots is 64 bits regardless of the host DMA address size.)
 *
 * Separate tables (both filter and route) used for IPv4 and IPv6.  There
 * are normally another set of "hashed" filter and route tables, which are
 * used with a hash of message metadata.  Hashed operation is not supported
 * by all IPA hardware (IPA v4.2 doesn't support hashed tables).
 *
 * Rules can be in local memory or in DRAM (system memory).  The offset of
 * an object (such as a route or filter table) in IPA-resident memory must
 * 128-byte aligned.  An object in system memory (such as a route or filter
 * rule) must be at an 8-byte aligned address.  We currently only place
 * route or filter rules in system memory.
 *
 * A rule consists of a contiguous block of 32-bit values terminated with
 * 32 zero bits.  A special "zero entry" rule consisting of 64 zero bits
 * represents "no filtering" or "no routing," and is the reset value for
 * filter or route table rules.
 *
 * Each filter rule is associated with an AP or modem TX endpoint, though
 * not all TX endpoints support filtering.  The first 64-bit slot in a
 * filter table is a bitmap indicating which endpoints have entries in
 * the table.  The low-order bit (bit 0) in this bitmap represents a
 * special global filter, which applies to all traffic.  This is not
 * used in the current code.  Bit 1, if set, indicates that there is an
 * entry (i.e. slot containing a system address referring to a rule) for
 * endpoint 0 in the table.  Bit 3, if set, indicates there is an entry
 * for endpoint 2, and so on.  Space is set aside in IPA local memory to
 * hold as many filter table entries as might be required, but typically
 * they are not all used.
 *
 * The AP initializes all entries in a filter table to refer to a "zero"
 * entry.  Once initialized the modem and AP update the entries for
 * endpoints they "own" directly.  Currently the AP does not use the
 * IPA filtering functionality.
 *
 *                    IPA Filter Table
 *                 ----------------------
 * endpoint bitmap | 0x0000000000000048 | Bits 3 and 6 set (endpoints 2 and 5)
 *                 |--------------------|
 * 1st endpoint    | 0x000123456789abc0 | DMA address for modem endpoint 2 rule
 *                 |--------------------|
 * 2nd endpoint    | 0x000123456789abf0 | DMA address for AP endpoint 5 rule
 *                 |--------------------|
 * (unused)        |                    | (Unused space in filter table)
 *                 |--------------------|
 *                          . . .
 *                 |--------------------|
 * (unused)        |                    | (Unused space in filter table)
 *                 ----------------------
 *
 * The set of available route rules is divided about equally between the AP
 * and modem.  The AP initializes all entries in a route table to refer to
 * a "zero entry".  Once initialized, the modem and AP are responsible for
 * updating their own entries.  All entries in a route table are usable,
 * though the AP currently does not use the IPA routing functionality.
 *
 *                    IPA Route Table
 *                 ----------------------
 * 1st modem route | 0x0001234500001100 | DMA address for first route rule
 *                 |--------------------|
 * 2nd modem route | 0x0001234500001140 | DMA address for second route rule
 *                 |--------------------|
 *                          . . .
 *                 |--------------------|
 * Last modem route| 0x0001234500002280 | DMA address for Nth route rule
 *                 |--------------------|
 * 1st AP route    | 0x0001234500001100 | DMA address for route rule (N+1)
 *                 |--------------------|
 * 2nd AP route    | 0x0001234500001140 | DMA address for next route rule
 *                 |--------------------|
 *                          . . .
 *                 |--------------------|
 * Last AP route   | 0x0001234500002280 | DMA address for last route rule
 *                 ----------------------
 */

/* Assignment of route table entries to the modem and AP */
#define IPA_ROUTE_MODEM_MIN		0
#define IPA_ROUTE_MODEM_COUNT		8

#define IPA_ROUTE_AP_MIN		IPA_ROUTE_MODEM_COUNT
#define IPA_ROUTE_AP_COUNT \
		(IPA_ROUTE_COUNT_MAX - IPA_ROUTE_MODEM_COUNT)

/* Filter or route rules consist of a set of 32-bit values followed by a
 * 32-bit all-zero rule list terminator.  The "zero rule" is simply an
 * all-zero rule followed by the list terminator.
 */
#define IPA_ZERO_RULE_SIZE(version) \
	 (IPA_IS_64BIT(version) ? 2 * sizeof(__le32) : sizeof(__le32))

/* Check things that can be validated at build time. */
static void ipa_table_validate_build(void)
{
	/* Filter and route tables contain DMA addresses that refer
	 * to filter or route rules.  But the size of a table entry
	 * is 64 bits regardless of what the size of an AP DMA address
	 * is.  A fixed constant defines the size of an entry, and
	 * code in ipa_table_init() uses a pointer to __le64 to
	 * initialize tables.
	 */
	BUILD_BUG_ON(sizeof(dma_addr_t) > sizeof(__le64));

	/* Impose a practical limit on the number of routes */
	BUILD_BUG_ON(IPA_ROUTE_COUNT_MAX > 32);
	/* The modem must be allotted at least one route table entry */
	BUILD_BUG_ON(!IPA_ROUTE_MODEM_COUNT);
	/* But it can't have more than what is available */
	BUILD_BUG_ON(IPA_ROUTE_MODEM_COUNT > IPA_ROUTE_COUNT_MAX);

}

/* v2.6L SRAM holds a bitmap plus 21 filter endpoints (0x58 bytes). */
static u32 ipa_filter_count_max(struct ipa *ipa)
{
	if (ipa->version <= IPA_VERSION_2_6L)
		return 21;

	return IPA_FILTER_COUNT_MAX;
}

static bool
ipa_table_valid_one(struct ipa *ipa, enum ipa_mem_id mem_id, bool route)
{
	const struct ipa_mem *mem = ipa_mem_find(ipa, mem_id);
	struct device *dev = &ipa->pdev->dev;
	u32 size;

	if (!mem) {
		dev_err(dev, "missing table region %u\n", mem_id);
		return false;
	}

	if (route)
		size = IPA_ROUTE_COUNT_MAX * IPA_TABLE_ENTRY_SIZE(ipa->version);
	else
		size = (1 + ipa_filter_count_max(ipa)) *
		       IPA_TABLE_ENTRY_SIZE(ipa->version);

	if (!ipa_cmd_table_valid(ipa, mem, route))
		return false;

	/* mem->size >= size is sufficient, but we'll demand more */
	if (mem->size == size)
		return true;

	/* Hashed table regions can be zero size if hashing is not supported */
	if (ipa_table_hash_support(ipa) && !mem->size)
		return true;

	dev_err(dev, "%s table region %u size 0x%02x, expected 0x%02x\n",
		route ? "route" : "filter", mem_id, mem->size, size);

	return false;
}

/* Verify the filter and route table memory regions are the expected size */
bool ipa_table_valid(struct ipa *ipa)
{
	bool valid;

	valid = ipa_table_valid_one(ipa, IPA_MEM_V4_FILTER, false);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V6_FILTER, false);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V4_ROUTE, true);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V6_ROUTE, true);

	if (!ipa_table_hash_support(ipa))
		return valid;

	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V4_FILTER_HASHED,
					     false);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V6_FILTER_HASHED,
					     false);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V4_ROUTE_HASHED,
					     true);
	valid = valid && ipa_table_valid_one(ipa, IPA_MEM_V6_ROUTE_HASHED,
					     true);

	return valid;
}

bool ipa_filter_map_valid(struct ipa *ipa, u32 filter_map)
{
	struct device *dev = &ipa->pdev->dev;
	u32 count;

	if (!filter_map) {
		dev_err(dev, "at least one filtering endpoint is required\n");

		return false;
	}

	count = hweight32(filter_map);
	if (count > ipa_filter_count_max(ipa)) {
		dev_err(dev, "too many filtering endpoints (%u, max %u)\n",
			count, ipa_filter_count_max(ipa));

		return false;
	}

	return true;
}

/* Zero entry count means no table, so just return a 0 address */
static dma_addr_t ipa_table_addr(struct ipa *ipa, bool filter_mask, u16 count)
{
	u32 skip;

	if (!count)
		return 0;

	/* v2.6L filter init count includes the bitmap slot (1 + 21). */
	WARN_ON(count > max_t(u32, 1 + ipa_filter_count_max(ipa),
			      IPA_ROUTE_COUNT_MAX));

	/* Skip over the zero rule and possibly the filter mask */
	skip = filter_mask ? 1 : 2;

	return ipa->table_addr + skip * IPA_TABLE_ENTRY_SIZE(ipa->version);
}

static void ipa_table_reset_add(struct ipa_trans *trans, bool filter,
				u16 first, u16 count, enum ipa_mem_id mem_id)
{
	struct ipa *ipa = container_of(trans->dma_subsys, struct ipa, dma_subsys);
	const struct ipa_mem *mem = ipa_mem_find(ipa, mem_id);
	dma_addr_t addr;
	u32 offset;
	u16 size;

	/* Nothing to do if the table memory region is empty or absent */
	if (!mem || !mem->size)
		return;

	if (filter)
		first++;	/* skip over bitmap */

	offset = mem->offset + first * IPA_TABLE_ENTRY_SIZE(ipa->version);
	size = count * IPA_TABLE_ENTRY_SIZE(ipa->version);
	addr = ipa_table_addr(ipa, false, count);

	ipa_cmd_dma_shared_mem_add(trans, offset, size, addr, true);
}

/* Reset entries in a single filter table belonging to either the AP or
 * modem to refer to the zero entry.  The memory region supplied will be
 * for the IPv4 and IPv6 non-hashed and hashed filter tables.
 */
static int
ipa_filter_reset_table(struct ipa *ipa, enum ipa_mem_id mem_id, bool modem)
{
	u32 ep_mask = ipa->filter_map;
	u32 count = hweight32(ep_mask);
	struct ipa_trans *trans;
	enum gsi_ee_id ee_id;

	trans = ipa_cmd_trans_alloc(ipa, count);
	if (!trans) {
		dev_err(&ipa->pdev->dev,
			"no transaction for %s filter reset\n",
			modem ? "modem" : "AP");
		return -EBUSY;
	}

	ee_id = modem ? GSI_EE_MODEM : GSI_EE_AP;
	while (ep_mask) {
		u32 endpoint_id = __ffs(ep_mask);
		struct ipa_endpoint *endpoint;

		ep_mask ^= BIT(endpoint_id);

		endpoint = &ipa->endpoint[endpoint_id];
		if (endpoint->ee_id != ee_id)
			continue;

		ipa_table_reset_add(trans, true, endpoint_id, 1, mem_id);
	}

	ipa_trans_commit_wait(trans);

	return 0;
}

/* Theoretically, each filter table could have more filter slots to
 * update than the maximum number of commands in a transaction.  So
 * we do each table separately.
 */
static int ipa_filter_reset(struct ipa *ipa, bool modem)
{
	int ret;

	ret = ipa_filter_reset_table(ipa, IPA_MEM_V4_FILTER, modem);
	if (ret)
		return ret;

	ret = ipa_filter_reset_table(ipa, IPA_MEM_V4_FILTER_HASHED, modem);
	if (ret)
		return ret;

	ret = ipa_filter_reset_table(ipa, IPA_MEM_V6_FILTER, modem);
	if (ret)
		return ret;
	ret = ipa_filter_reset_table(ipa, IPA_MEM_V6_FILTER_HASHED, modem);

	return ret;
}

/* The AP routes and modem routes are each contiguous within the
 * table.  We can update each table with a single command, and we
 * won't exceed the per-transaction command limit.
 * */
static int ipa_route_reset(struct ipa *ipa, bool modem)
{
	struct ipa_trans *trans;
	u16 first;
	u16 count;

	trans = ipa_cmd_trans_alloc(ipa, 4);
	if (!trans) {
		dev_err(&ipa->pdev->dev,
			"no transaction for %s route reset\n",
			modem ? "modem" : "AP");
		return -EBUSY;
	}

	if (modem) {
		first = IPA_ROUTE_MODEM_MIN;
		count = IPA_ROUTE_MODEM_COUNT;
	} else {
		first = IPA_ROUTE_AP_MIN;
		count = IPA_ROUTE_AP_COUNT;
	}

	ipa_table_reset_add(trans, false, first, count, IPA_MEM_V4_ROUTE);
	ipa_table_reset_add(trans, false, first, count,
			    IPA_MEM_V4_ROUTE_HASHED);

	ipa_table_reset_add(trans, false, first, count, IPA_MEM_V6_ROUTE);
	ipa_table_reset_add(trans, false, first, count,
			    IPA_MEM_V6_ROUTE_HASHED);

	ipa_trans_commit_wait(trans);

	return 0;
}

void ipa_table_reset(struct ipa *ipa, bool modem)
{
	struct device *dev = &ipa->pdev->dev;
	const char *ee_name;
	int ret;

	ee_name = modem ? "modem" : "AP";

	/* Report errors, but reset filter and route tables */
	ret = ipa_filter_reset(ipa, modem);
	if (ret)
		dev_err(dev, "error %d resetting filter table for %s\n",
				ret, ee_name);

	ret = ipa_route_reset(ipa, modem);
	if (ret)
		dev_err(dev, "error %d resetting route table for %s\n",
				ret, ee_name);
}

int ipa_table_hash_flush(struct ipa *ipa)
{
	u32 offset = ipa_reg_filt_rout_hash_flush_offset(ipa->version);
	struct ipa_trans *trans;
	u32 val;

	if (!ipa_table_hash_support(ipa))
		return 0;

	trans = ipa_cmd_trans_alloc(ipa, 1);
	if (!trans) {
		dev_err(&ipa->pdev->dev, "no transaction for hash flush\n");
		return -EBUSY;
	}

	val = IPV4_FILTER_HASH_FMASK | IPV6_FILTER_HASH_FMASK;
	val |= IPV6_ROUTER_HASH_FMASK | IPV4_ROUTER_HASH_FMASK;

	ipa_cmd_register_write_add(trans, offset, val, val, false);

	ipa_trans_commit_wait(trans);

	return 0;
}

static void ipa_table_init_add(struct ipa_trans *trans, bool filter,
			       enum ipa_cmd_opcode opcode,
			       enum ipa_mem_id mem_id,
			       enum ipa_mem_id hash_mem_id)
{
	struct ipa *ipa = container_of(trans->dma_subsys, struct ipa, dma_subsys);
	const struct ipa_mem *hash_mem = ipa_mem_find(ipa, hash_mem_id);
	const struct ipa_mem *mem = ipa_mem_find(ipa, mem_id);
	dma_addr_t hash_addr;
	dma_addr_t addr;
	u16 hash_count;
	u16 hash_size;
	u16 count;
	u16 size;

	/* The number of filtering endpoints determines number of entries
	 * in the filter table.  The hashed and non-hashed filter table
	 * will have the same number of entries.  The size of the route
	 * table region determines the number of entries it has.
	 */
	if (!mem)
		return;

	if (filter) {
		/* Include one extra "slot" to hold the filter map itself */
		count = 1 + hweight32(ipa->filter_map);
		hash_count = (hash_mem && hash_mem->size) ? count : 0;
	} else {
		count = mem->size / IPA_TABLE_ENTRY_SIZE(ipa->version);
		hash_count = (hash_mem && hash_mem->size) ?
			hash_mem->size / IPA_TABLE_ENTRY_SIZE(ipa->version) : 0;
	}
	size = count * IPA_TABLE_ENTRY_SIZE(ipa->version);
	hash_size = hash_count * IPA_TABLE_ENTRY_SIZE(ipa->version);

	addr = ipa_table_addr(ipa, filter, count);
	hash_addr = ipa_table_addr(ipa, filter, hash_count);

	ipa_cmd_table_init_add(trans, opcode, size, mem->offset, addr,
			       hash_size, hash_mem ? hash_mem->offset : 0,
			       hash_addr);
}

/* The route slot stores the DMA address of this rule, so the buffer has
 * to stay mapped until the driver is removed.
 */
static void *ipa_wan_virt;
static dma_addr_t ipa_wan_addr;
static size_t ipa_wan_size;

/* Downstream v2.6L gives the modem route indices 0..6. Index 7 is the
 * first AP slot, which is where ipa_dflt_wan_rt is installed. The rule
 * is a match-all (no equations) to the AP modem RX pipe, and it inserts
 * the 4-byte QMAP header at the start of the local header table.
 * Header byte 1 is mux id 1, the only PDN this phone opens.
 */
#define IPA_WAN_ROUTE_IDX	7
#define IPA_WAN_PTR_OFF		128
#define IPA_WAN_HDR_OFF		256

static void ipa_wan_route_free(struct device *dev)
{
	if (!ipa_wan_virt)
		return;

	dma_free_coherent(dev, ipa_wan_size, ipa_wan_virt, ipa_wan_addr);
	ipa_wan_virt = NULL;
	ipa_wan_addr = 0;
	ipa_wan_size = 0;
}

/* Install the mux-1 downlink route after the modem is up.
 * Four header bytes at the end of the local header region, and
 * route slots 7-8 (the first AP indices) send to the modem RX
 * pipe with that header. Filter tables are not touched.
 */
int ipa_wan_mux_register(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	const struct ipa_mem *hdr_mem;
	const struct ipa_mem *v4_mem;
	const struct ipa_mem *v6_mem;
	struct ipa_endpoint *rx;
	struct ipa_trans *trans;
	dma_addr_t hdr_dma;
	dma_addr_t ptr_dma;
	u32 entry_size;
	__le32 *rule;
	__le32 *slot;
	u8 *hdr;
	u32 pipe;
	u32 hdr_off;
	u32 hdr_words;
	int ret;

	if (ipa->version > IPA_VERSION_2_6L)
		return 0;

	rx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX];
	hdr_mem = ipa_mem_find(ipa, IPA_MEM_MODEM_HEADER);
	v4_mem = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE);
	v6_mem = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE);
	if (!rx || !hdr_mem || !hdr_mem->size || !v4_mem || !v6_mem)
		return -ENODEV;

	pipe = rx->endpoint_id;
	entry_size = IPA_TABLE_ENTRY_SIZE(ipa->version);
	if (IPA_WAN_ROUTE_IDX + 1 >= v4_mem->size / entry_size)
		return -EINVAL;

	/* Route slots 7-8 hold this buffer's address. Freeing it on a
	 * second INSTALL_FILTER left the IPA fetching the rule from freed
	 * memory until the new DMA landed. Allocate once and rewrite it.
	 */
	if (ipa_wan_virt && ipa_wan_size != IPA_WAN_HDR_OFF + hdr_mem->size)
		ipa_wan_route_free(dev);
	if (!ipa_wan_virt) {
		ipa_wan_size = IPA_WAN_HDR_OFF + hdr_mem->size;
		ipa_wan_virt = dma_alloc_coherent(dev, ipa_wan_size,
						  &ipa_wan_addr, GFP_KERNEL);
		if (!ipa_wan_virt)
			return -ENOMEM;
	}

	memset(ipa_wan_virt, 0, ipa_wan_size);

	/* Header offset in the route rule is in 32-bit words from the
	 * start of the local header table. Keep it at the end so the
	 * bytes the modem already wrote stay put.
	 */
	hdr_off = hdr_mem->size - 4;
	hdr_words = hdr_off >> 2;
	rule = ipa_wan_virt;
	rule[0] = cpu_to_le32((pipe << 16) | (hdr_words << 22));
	rule[1] = 0;

	slot = ipa_wan_virt + IPA_WAN_PTR_OFF;
	slot[0] = cpu_to_le32(lower_32_bits(ipa_wan_addr));
	slot[1] = slot[0];

	hdr = ipa_wan_virt + IPA_WAN_HDR_OFF;
	hdr[0] = 0;
	hdr[1] = 1;
	hdr[2] = 0;
	hdr[3] = 0;

	if (upper_32_bits(ipa_wan_addr))
		dev_warn(dev, "WAN route DMA address above 4 GiB\n");

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}

	trans = ipa_cmd_trans_alloc(ipa, 3);
	if (!trans) {
		dev_err(dev, "no transaction for mux route\n");
		ret = -EBUSY;
		goto out;
	}

	hdr_dma = ipa_wan_addr + IPA_WAN_HDR_OFF;
	ptr_dma = ipa_wan_addr + IPA_WAN_PTR_OFF;
	ipa_cmd_dma_shared_mem_add(trans, hdr_mem->offset + hdr_off, 4,
				   hdr_dma, true);
	ipa_cmd_dma_shared_mem_add(trans,
				   v4_mem->offset + IPA_WAN_ROUTE_IDX * entry_size,
				   entry_size * 2, ptr_dma, true);
	ipa_cmd_dma_shared_mem_add(trans,
				   v6_mem->offset + IPA_WAN_ROUTE_IDX * entry_size,
				   entry_size * 2, ptr_dma, true);
	ipa_trans_commit_wait(trans);

	dev_info(dev, "IPA mux 1 header +%u route %u-%u -> endpoint %u word %08x\n",
		 hdr_off, IPA_WAN_ROUTE_IDX, IPA_WAN_ROUTE_IDX + 1, pipe,
		 (pipe << 16) | (hdr_words << 22));
	ret = 0;
out:
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return ret;
}

int ipa_table_setup(struct ipa *ipa)
{
	struct ipa_trans *trans;

	trans = ipa_cmd_trans_alloc(ipa, 4);
	if (!trans) {
		dev_err(&ipa->pdev->dev, "no transaction for table setup\n");
		return -EBUSY;
	}

	ipa_table_init_add(trans, false, IPA_CMD_IP_V4_ROUTING_INIT,
			   IPA_MEM_V4_ROUTE, IPA_MEM_V4_ROUTE_HASHED);

	ipa_table_init_add(trans, false, IPA_CMD_IP_V6_ROUTING_INIT,
			   IPA_MEM_V6_ROUTE, IPA_MEM_V6_ROUTE_HASHED);

	ipa_table_init_add(trans, true, IPA_CMD_IP_V4_FILTER_INIT,
			   IPA_MEM_V4_FILTER, IPA_MEM_V4_FILTER_HASHED);

	ipa_table_init_add(trans, true, IPA_CMD_IP_V6_FILTER_INIT,
			   IPA_MEM_V6_FILTER, IPA_MEM_V6_FILTER_HASHED);

	ipa_trans_commit_wait(trans);

	/* The per-mux header and downlink route are installed after the
	 * modem has finished INIT_DRIVER. Writing them here wipes the
	 * header table before the modem owns it.
	 */
	return 0;
}

/**
 * ipa_filter_tuple_zero() - Zero an endpoint's hashed filter tuple
 * @endpoint:	Endpoint whose filter hash tuple should be zeroed
 *
 * Endpoint must be for the AP (not modem) and support filtering. Updates
 * the filter hash values without changing route ones.
 */
static void ipa_filter_tuple_zero(struct ipa_endpoint *endpoint)
{
	u32 endpoint_id = endpoint->endpoint_id;
	u32 offset;
	u32 val;

	offset = IPA_REG_ENDP_FILTER_ROUTER_HSH_CFG_N_OFFSET(endpoint_id);

	val = ioread32(endpoint->ipa->reg_virt + offset);

	/* Zero all filter-related fields, preserving the rest */
	u32p_replace_bits(&val, 0, IPA_REG_ENDP_FILTER_HASH_MSK_ALL);

	iowrite32(val, endpoint->ipa->reg_virt + offset);
}

/* Configure a hashed filter table; there is no ipa_filter_deconfig() */
static void ipa_filter_config(struct ipa *ipa, bool modem)
{
	enum gsi_ee_id ee_id = modem ? GSI_EE_MODEM : GSI_EE_AP;
	u32 ep_mask = ipa->filter_map;

	if (!ipa_table_hash_support(ipa))
		return;

	while (ep_mask) {
		u32 endpoint_id = __ffs(ep_mask);
		struct ipa_endpoint *endpoint;

		ep_mask ^= BIT(endpoint_id);

		endpoint = &ipa->endpoint[endpoint_id];
		if (endpoint->ee_id == ee_id)
			ipa_filter_tuple_zero(endpoint);
	}
}

static bool ipa_route_id_modem(u32 route_id)
{
	return route_id >= IPA_ROUTE_MODEM_MIN &&
		route_id <= IPA_ROUTE_MODEM_MIN + IPA_ROUTE_MODEM_COUNT - 1;
}

/**
 * ipa_route_tuple_zero() - Zero a hashed route table entry tuple
 * @ipa:	IPA pointer
 * @route_id:	Route table entry whose hash tuple should be zeroed
 *
 * Updates the route hash values without changing filter ones.
 */
static void ipa_route_tuple_zero(struct ipa *ipa, u32 route_id)
{
	u32 offset = IPA_REG_ENDP_FILTER_ROUTER_HSH_CFG_N_OFFSET(route_id);
	u32 val;

	val = ioread32(ipa->reg_virt + offset);

	/* Zero all route-related fields, preserving the rest */
	u32p_replace_bits(&val, 0, IPA_REG_ENDP_ROUTER_HASH_MSK_ALL);

	iowrite32(val, ipa->reg_virt + offset);
}

/* Configure a hashed route table; there is no ipa_route_deconfig() */
static void ipa_route_config(struct ipa *ipa, bool modem)
{
	u32 route_id;

	if (!ipa_table_hash_support(ipa))
		return;

	for (route_id = 0; route_id < IPA_ROUTE_COUNT_MAX; route_id++)
		if (ipa_route_id_modem(route_id) == modem)
			ipa_route_tuple_zero(ipa, route_id);
}

/* Configure a filter and route tables; there is no ipa_table_deconfig() */
void ipa_table_config(struct ipa *ipa)
{
	ipa_filter_config(ipa, false);
	ipa_filter_config(ipa, true);
	ipa_route_config(ipa, false);
	ipa_route_config(ipa, true);
}

static inline void *ipa_table_write(enum ipa_version version,
				   void *virt, u64 value)
{
	if (IPA_IS_64BIT(version)) {
		__le64 *ptr = virt;
		*ptr = cpu_to_le64(value);
	} else {
		__le32 *ptr = virt;
		*ptr = cpu_to_le32(value);
	}
	return virt + IPA_TABLE_ENTRY_SIZE(version);
}

/*
 * Initialize a coherent DMA allocation containing initialized filter and
 * route table data.  This is used when initializing or resetting the IPA
 * filter or route table.
 *
 * The first entry in a filter table contains a bitmap indicating which
 * endpoints contain entries in the table.  In addition to that first entry,
 * there are at most IPA_FILTER_COUNT_MAX entries that follow.  Filter table
 * entries are 64 bits wide, and (other than the bitmap) contain the DMA
 * address of a filter rule.  A "zero rule" indicates no filtering, and
 * consists of 64 bits of zeroes.  When a filter table is initialized (or
 * reset) its entries are made to refer to the zero rule.
 *
 * Each entry in a route table is the DMA address of a routing rule.  For
 * routing there is also a 64-bit "zero rule" that means no routing, and
 * when a route table is initialized or reset, its entries are made to refer
 * to the zero rule.  The zero rule is shared for route and filter tables.
 *
 * Note that the IPA hardware requires a filter or route rule address to be
 * aligned on a 128 byte boundary.  The coherent DMA buffer we allocate here
 * has a minimum alignment, and we place the zero rule at the base of that
 * allocated space.  In ipa_table_init() we verify the minimum DMA allocation
 * meets our requirement.
 *
 *	     +-------------------+
 *	 --> |     zero rule     |
 *	/    |-------------------|
 *	|    |     filter mask   |
 *	|\   |-------------------|
 *	| ---- zero rule address | \
 *	|\   |-------------------|  |
 *	| ---- zero rule address |  |	IPA_FILTER_COUNT_MAX
 *	|    |-------------------|   >	or IPA_ROUTE_COUNT_MAX,
 *	|	      ...	    |	whichever is greater
 *	 \   |-------------------|  |
 *	  ---- zero rule address | /
 *	     +-------------------+
 */
int ipa_table_init(struct ipa *ipa)
{
	u32 count = max_t(u32, ipa_filter_count_max(ipa), IPA_ROUTE_COUNT_MAX);
	enum ipa_version version = ipa->version;
	struct device *dev = &ipa->pdev->dev;
	u64 filter_map = ipa->filter_map << 1;
	dma_addr_t addr;
	void *virt;
	size_t size;

	ipa_table_validate_build();

	/* The IPA hardware requires route and filter table rules to be
	 * aligned on a 128-byte boundary.  We put the "zero rule" at the
	 * base of the table area allocated here.  The DMA address returned
	 * by dma_alloc_coherent() is guaranteed to be a power-of-2 number
	 * of pages, which satisfies the rule alignment requirement.
	 */
	size = IPA_ZERO_RULE_SIZE(ipa->version) +
	       (1 + count) * IPA_TABLE_ENTRY_SIZE(ipa->version);
	virt = dma_alloc_coherent(dev, size, &addr, GFP_KERNEL);
	if (!virt)
		return -ENOMEM;

	ipa->table_virt = virt;
	ipa->table_addr = addr;

	/* First slot is the zero rule */
	virt = ipa_table_write(version, virt, 0);

	/* Next is the filter table bitmap.  The "soft" bitmap value
	 * must be converted to the hardware representation by shifting
	 * it left one position.  (Bit 0 repesents global filtering,
	 * which is possible but not used.)
	 */
	/* Downstream _ipa_init_flt4_v2(): (0xFFFFF << 1) | 1, global plus
	 * pipes 0..19, which is what fits the 22-word table. Shifting the
	 * 21-bit soft map gave 0x3fffff.
	 */
	if (version <= IPA_VERSION_2_6L)
		filter_map = (0xFFFFFull << 1) | 1;

	virt = ipa_table_write(version, virt, filter_map);

	/* All the rest contain the DMA address of the zero rule */
	while (count--)
		virt = ipa_table_write(version, virt, addr);

	return 0;
}

static void *ipa_flt_virt;
static dma_addr_t ipa_flt_addr;
static size_t ipa_flt_size;

static void ipa_flt_table_free(struct device *dev)
{
	if (!ipa_flt_virt)
		return;

	dma_free_coherent(dev, ipa_flt_size, ipa_flt_virt, ipa_flt_addr);
	ipa_flt_virt = NULL;
	ipa_flt_addr = 0;
	ipa_flt_size = 0;
}

int ipa_filter_endpoint_rules(struct ipa *ipa, u32 endpoint_id,
			      const void *v4, size_t v4_len,
			      const void *v6, size_t v6_len)
{
	struct device *dev = &ipa->pdev->dev;
	const struct ipa_mem *v4_mem = ipa_mem_find(ipa, IPA_MEM_V4_FILTER);
	const struct ipa_mem *v6_mem = ipa_mem_find(ipa, IPA_MEM_V6_FILTER);
	struct ipa_trans *trans;
	u32 entry = IPA_TABLE_ENTRY_SIZE(ipa->version);
	size_t v4_off = 0, v6_off = 0, ptr_off, total = 0;
	u8 *virt;
	__le32 *slot;
	int ret, ncmd = 0;

	if (!v4_len && !v6_len)
		return 0;
	if (entry != sizeof(__le32) || !v4_mem || !v6_mem)
		return -EINVAL;
	/* v2 filter table: word 0 bitmap, word 1 global, pipe N at word
	 * N + 2 (downstream ipa_flt.c: v4_flt_ofst + 8 + N * 4).
	 */
	if ((endpoint_id + 2) * entry + entry > v4_mem->size)
		return -EINVAL;

	if (v4_len) {
		v4_off = 0;
		total = ALIGN(v4_len, 128);
	}
	if (v6_len) {
		v6_off = total;
		total = ALIGN(total + v6_len, 128);
	}
	ptr_off = total;
	total += 8;

	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}

	ipa_flt_table_free(dev);
	virt = dma_alloc_coherent(dev, total, &ipa_flt_addr, GFP_KERNEL);
	if (!virt) {
		ret = -ENOMEM;
		goto out;
	}
	ipa_flt_virt = virt;
	ipa_flt_size = total;
	memset(virt, 0, total);
	slot = (__le32 *)(virt + ptr_off);
	if (v4_len) {
		memcpy(virt + v4_off, v4, v4_len);
		slot[0] = cpu_to_le32(lower_32_bits(ipa_flt_addr + v4_off));
		ncmd++;
	}
	if (v6_len) {
		memcpy(virt + v6_off, v6, v6_len);
		slot[1] = cpu_to_le32(lower_32_bits(ipa_flt_addr + v6_off));
		ncmd++;
	}
	if (upper_32_bits(ipa_flt_addr))
		dev_warn(dev, "filter rule DMA address above 4 GiB\n");

	trans = ipa_cmd_trans_alloc(ipa, ncmd);
	if (!trans) {
		ipa_flt_table_free(dev);
		ret = -EBUSY;
		goto out;
	}
	if (v4_len)
		ipa_cmd_dma_shared_mem_add(trans,
			v4_mem->offset + (endpoint_id + 2) * entry,
			entry, ipa_flt_addr + ptr_off, true);
	if (v6_len)
		ipa_cmd_dma_shared_mem_add(trans,
			v6_mem->offset + (endpoint_id + 2) * entry,
			entry, ipa_flt_addr + ptr_off + sizeof(__le32), true);
	ipa_trans_commit_wait(trans);
	dev_info(dev, "IPA filter endpoint %u v4 %zu v6 %zu\n",
		 endpoint_id, v4_len, v6_len);
	ret = 0;
out:
	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return ret;
}

static void ipa_route_log_one(struct ipa *ipa, const char *tag,
			      const __le32 *slots, u32 zero)
{
	struct device *dev = &ipa->pdev->dev;
	u32 i;

	dev_info(dev,
		 "IPA route %s %08x %08x %08x %08x %08x %08x %08x %08x %08x zero %08x\n",
		 tag,
		 le32_to_cpu(slots[0]), le32_to_cpu(slots[1]),
		 le32_to_cpu(slots[2]), le32_to_cpu(slots[3]),
		 le32_to_cpu(slots[4]), le32_to_cpu(slots[5]),
		 le32_to_cpu(slots[6]), le32_to_cpu(slots[7]),
		 le32_to_cpu(slots[8]), zero);

	/* Small values are offsets into local SRAM, not DMA addresses. */
	for (i = 0; i < 3; i++) {
		u32 off = le32_to_cpu(slots[i]);
		__le32 *rule;

		if (!off || off == zero || off + 16 > ipa->mem_size)
			continue;
		rule = ipa->mem_virt + ipa->mem_offset + off;
		dev_info(dev, "IPA route %s[%u] @%x %08x %08x %08x %08x\n",
			 tag, i, off,
			 le32_to_cpu(rule[0]), le32_to_cpu(rule[1]),
			 le32_to_cpu(rule[2]), le32_to_cpu(rule[3]));
	}
}

int ipa_route_log_slots(struct ipa *ipa)
{
	struct device *dev = &ipa->pdev->dev;
	const struct ipa_mem *v4_mem;
	const struct ipa_mem *v6_mem;
	u32 zero;
	int ret;

	if (ipa->version > IPA_VERSION_2_6L)
		return 0;

	v4_mem = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE);
	v6_mem = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE);
	if (!v4_mem || !v6_mem || !ipa->mem_virt || !ipa->table_addr)
		return -ENODEV;

	zero = lower_32_bits(ipa->table_addr);
	ret = pm_runtime_get_sync(dev);
	if (ret < 0) {
		pm_runtime_put_noidle(dev);
		return ret;
	}

	ipa_route_log_one(ipa, "v4",
			  ipa->mem_virt + ipa->mem_offset + v4_mem->offset,
			  zero);
	ipa_route_log_one(ipa, "v6",
			  ipa->mem_virt + ipa->mem_offset + v6_mem->offset,
			  zero);

	pm_runtime_mark_last_busy(dev);
	pm_runtime_put_autosuspend(dev);
	return 0;
}

void ipa_table_exit(struct ipa *ipa)
{
	u32 count = max_t(u32, ipa_filter_count_max(ipa), IPA_ROUTE_COUNT_MAX);
	struct device *dev = &ipa->pdev->dev;
	size_t size;

	size = IPA_ZERO_RULE_SIZE(ipa->version) +
	       (1 + count) * IPA_TABLE_ENTRY_SIZE(ipa->version);

	dma_free_coherent(dev, size, ipa->table_virt, ipa->table_addr);
	ipa->table_addr = 0;
	ipa->table_virt = NULL;
	ipa_wan_route_free(dev);
	ipa_flt_table_free(dev);
}
