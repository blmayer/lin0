// SPDX-License-Identifier: GPL-2.0

#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/unaligned.h>
#include <linux/soc/qcom/qmi.h>

#include "ipa.h"
#include "ipa_endpoint.h"
#include "ipa_qmi.h"
#include "ipa_qmi_filter.h"
#include "ipa_table.h"

void ipa_wan_path(struct ipa *ipa);
void ipa_note_filter_sram(struct ipa *ipa);
void ipa_flt_modem_take(void);

#define IPA_FLT_HANDLE0	69
#define IPA_FLT_KEEP	35

#define EI_END { .data_type = QMI_EOTI }
#define EI_U8(s, f) { \
	.data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), \
	.offset = offsetof(s, f) }
#define EI_U16(s, f) { \
	.data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1, .elem_size = sizeof(u16), \
	.offset = offsetof(s, f) }
#define EI_U32(s, f) { \
	.data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), \
	.offset = offsetof(s, f) }
#define EI_ENUM(s, f) { \
	.data_type = QMI_SIGNED_4_BYTE_ENUM, .elem_len = 1, .elem_size = sizeof(u32), \
	.offset = offsetof(s, f) }
#define EI_OPT(s, f, t) { \
	.data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), \
	.tlv_type = t, .offset = offsetof(s, f) }
#define EI_LEN8(s, f, t) { \
	.data_type = QMI_DATA_LEN, .elem_len = 1, .elem_size = sizeof(u8), \
	.tlv_type = t, .offset = offsetof(s, f) }
#define EI_TLV_U32(s, f, t) { \
	.data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1, .elem_size = sizeof(u32), \
	.tlv_type = t, .offset = offsetof(s, f) }
#define EI_STRUCT(s, f, n, kind, arr, ei) { \
	.data_type = QMI_STRUCT, .elem_len = n, \
	.elem_size = sizeof(struct s), .array_type = kind, \
	.offset = offsetof(struct s, f), .ei_array = ei }
#define EI_BYTES(s, f, n) { \
	.data_type = QMI_UNSIGNED_1_BYTE, .elem_len = n, .elem_size = sizeof(u8), \
	.array_type = STATIC_ARRAY, .offset = offsetof(s, f) }

static const struct qmi_elem_info ipa_flt_range16_ei[] = {
	EI_U8(struct ipa_flt_range16, offset),
	EI_U16(struct ipa_flt_range16, range_low),
	EI_U16(struct ipa_flt_range16, range_high),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_meq32_ei[] = {
	EI_U8(struct ipa_flt_meq32, offset),
	EI_U32(struct ipa_flt_meq32, mask),
	EI_U32(struct ipa_flt_meq32, value),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_eq16_ei[] = {
	EI_U8(struct ipa_flt_eq16, offset),
	EI_U16(struct ipa_flt_eq16, value),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_eq32_ei[] = {
	EI_U8(struct ipa_flt_eq32, offset),
	EI_U32(struct ipa_flt_eq32, value),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_meq128_ei[] = {
	EI_U8(struct ipa_flt_meq128, offset),
	EI_BYTES(struct ipa_flt_meq128, mask, 16),
	EI_BYTES(struct ipa_flt_meq128, value, 16),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_rule_ei[] = {
	EI_U16(struct ipa_flt_rule, rule_eq_bitmap),
	EI_U8(struct ipa_flt_rule, tos_eq_present),
	EI_U8(struct ipa_flt_rule, tos_eq),
	EI_U8(struct ipa_flt_rule, protocol_eq_present),
	EI_U8(struct ipa_flt_rule, protocol_eq),
	EI_U8(struct ipa_flt_rule, num_ihl_offset_range_16),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_EQ16,
		.elem_size = sizeof(struct ipa_flt_range16),
		.array_type = STATIC_ARRAY,
		.offset = offsetof(struct ipa_flt_rule, ihl_offset_range_16),
		.ei_array = ipa_flt_range16_ei,
	},
	EI_U8(struct ipa_flt_rule, num_offset_meq_32),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_MEQ32,
		.elem_size = sizeof(struct ipa_flt_meq32),
		.array_type = STATIC_ARRAY,
		.offset = offsetof(struct ipa_flt_rule, offset_meq_32),
		.ei_array = ipa_flt_meq32_ei,
	},
	EI_U8(struct ipa_flt_rule, tc_eq_present),
	EI_U8(struct ipa_flt_rule, tc_eq),
	EI_U8(struct ipa_flt_rule, flow_eq_present),
	EI_U32(struct ipa_flt_rule, flow_eq),
	EI_U8(struct ipa_flt_rule, ihl_offset_eq_16_present),
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct ipa_flt_eq16),
		.offset = offsetof(struct ipa_flt_rule, ihl_offset_eq_16),
		.ei_array = ipa_flt_eq16_ei,
	},
	EI_U8(struct ipa_flt_rule, ihl_offset_eq_32_present),
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct ipa_flt_eq32),
		.offset = offsetof(struct ipa_flt_rule, ihl_offset_eq_32),
		.ei_array = ipa_flt_eq32_ei,
	},
	EI_U8(struct ipa_flt_rule, num_ihl_offset_meq_32),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_MEQ32,
		.elem_size = sizeof(struct ipa_flt_meq32),
		.array_type = STATIC_ARRAY,
		.offset = offsetof(struct ipa_flt_rule, ihl_offset_meq_32),
		.ei_array = ipa_flt_meq32_ei,
	},
	EI_U8(struct ipa_flt_rule, num_offset_meq_128),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_MEQ128,
		.elem_size = sizeof(struct ipa_flt_meq128),
		.array_type = STATIC_ARRAY,
		.offset = offsetof(struct ipa_flt_rule, offset_meq_128),
		.ei_array = ipa_flt_meq128_ei,
	},
	EI_U8(struct ipa_flt_rule, metadata_meq32_present),
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct ipa_flt_meq32),
		.offset = offsetof(struct ipa_flt_rule, metadata_meq32),
		.ei_array = ipa_flt_meq32_ei,
	},
	EI_U8(struct ipa_flt_rule, ipv4_frag_eq_present),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_spec_ei[] = {
	EI_U32(struct ipa_flt_spec, filter_spec_identifier),
	EI_ENUM(struct ipa_flt_spec, ip_type),
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct ipa_flt_rule),
		.offset = offsetof(struct ipa_flt_spec, filter_rule),
		.ei_array = ipa_flt_rule_ei,
	},
	EI_ENUM(struct ipa_flt_spec, filter_action),
	EI_U8(struct ipa_flt_spec, is_routing_table_index_valid),
	EI_U32(struct ipa_flt_spec, route_table_index),
	EI_U8(struct ipa_flt_spec, is_mux_id_valid),
	EI_U32(struct ipa_flt_spec, mux_id),
	EI_END,
};

const struct qmi_elem_info ipa_install_filter_req_ei[] = {
	EI_OPT(struct ipa_install_filter_req, filter_spec_list_valid, 0x10),
	EI_LEN8(struct ipa_install_filter_req, filter_spec_list_len, 0x10),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_DECODE,
		.elem_size = sizeof(struct ipa_flt_spec),
		.array_type = VAR_LEN_ARRAY, .tlv_type = 0x10,
		.offset = offsetof(struct ipa_install_filter_req, filter_spec_list),
		.ei_array = ipa_flt_spec_ei,
	},
	EI_OPT(struct ipa_install_filter_req, source_pipe_index_valid, 0x11),
	EI_TLV_U32(struct ipa_install_filter_req, source_pipe_index, 0x11),
	EI_OPT(struct ipa_install_filter_req, num_ipv4_filters_valid, 0x12),
	EI_TLV_U32(struct ipa_install_filter_req, num_ipv4_filters, 0x12),
	EI_OPT(struct ipa_install_filter_req, num_ipv6_filters_valid, 0x13),
	EI_TLV_U32(struct ipa_install_filter_req, num_ipv6_filters, 0x13),
	EI_OPT(struct ipa_install_filter_req, xlat_filter_indices_list_valid, 0x14),
	EI_LEN8(struct ipa_install_filter_req, xlat_filter_indices_list_len, 0x14),
	{
		.data_type = QMI_UNSIGNED_4_BYTE, .elem_len = IPA_FLT_DECODE,
		.elem_size = sizeof(u32), .array_type = VAR_LEN_ARRAY,
		.tlv_type = 0x14,
		.offset = offsetof(struct ipa_install_filter_req,
				   xlat_filter_indices_list),
	},
	EI_END,
};

struct ipa_flt_handle_map {
	u32 filter_spec_identifier;
	u32 filter_handle;
};

struct ipa_flt_install_resp {
	struct qmi_response_type_v01 rsp;
	u8 filter_handle_list_valid;
	u32 filter_handle_list_len;
	struct ipa_flt_handle_map filter_handle_list[IPA_FLT_KEEP];
};

static const struct qmi_elem_info ipa_flt_handle_map_ei[] = {
	EI_U32(struct ipa_flt_handle_map, filter_spec_identifier),
	EI_U32(struct ipa_flt_handle_map, filter_handle),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_install_resp_ei[] = {
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct qmi_response_type_v01),
		.tlv_type = 0x02,
		.offset = offsetof(struct ipa_flt_install_resp, rsp),
		.ei_array = qmi_response_type_v01_ei,
	},
	EI_OPT(struct ipa_flt_install_resp, filter_handle_list_valid, 0x10),
	EI_LEN8(struct ipa_flt_install_resp, filter_handle_list_len, 0x10),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_KEEP,
		.elem_size = sizeof(struct ipa_flt_handle_map),
		.array_type = VAR_LEN_ARRAY, .tlv_type = 0x10,
		.offset = offsetof(struct ipa_flt_install_resp, filter_handle_list),
		.ei_array = ipa_flt_handle_map_ei,
	},
	EI_END,
};

struct ipa_flt_index_map {
	u32 filter_handle;
	u32 filter_index;
};

struct ipa_flt_notify_req {
	u32 source_pipe_index;
	u16 install_status;
	u32 filter_index_list_len;
	struct ipa_flt_index_map filter_index_list[IPA_FLT_KEEP];
};

struct ipa_flt_notify_resp {
	struct qmi_response_type_v01 rsp;
};

static const struct qmi_elem_info ipa_flt_index_map_ei[] = {
	EI_U32(struct ipa_flt_index_map, filter_handle),
	EI_U32(struct ipa_flt_index_map, filter_index),
	EI_END,
};

static const struct qmi_elem_info ipa_flt_notify_req_ei[] = {
	EI_TLV_U32(struct ipa_flt_notify_req, source_pipe_index, 0x01),
	{
		.data_type = QMI_UNSIGNED_2_BYTE, .elem_len = 1,
		.elem_size = sizeof(u16), .tlv_type = 0x02,
		.offset = offsetof(struct ipa_flt_notify_req, install_status),
	},
	EI_LEN8(struct ipa_flt_notify_req, filter_index_list_len, 0x03),
	{
		.data_type = QMI_STRUCT, .elem_len = IPA_FLT_KEEP,
		.elem_size = sizeof(struct ipa_flt_index_map),
		.array_type = VAR_LEN_ARRAY, .tlv_type = 0x03,
		.offset = offsetof(struct ipa_flt_notify_req, filter_index_list),
		.ei_array = ipa_flt_index_map_ei,
	},
	EI_END,
};

static const struct qmi_elem_info ipa_flt_notify_resp_ei[] = {
	{
		.data_type = QMI_STRUCT, .elem_len = 1,
		.elem_size = sizeof(struct qmi_response_type_v01),
		.tlv_type = 0x02,
		.offset = offsetof(struct ipa_flt_notify_resp, rsp),
		.ei_array = qmi_response_type_v01_ei,
	},
	EI_END,
};

struct ipa_flt_saved {
	u32 handle;
	u32 index;
	bool v6;
	struct ipa_flt_spec spec;
};

static DEFINE_MUTEX(ipa_flt_lock);
static struct ipa_flt_saved ipa_flt_saved[IPA_FLT_KEEP];
static u32 ipa_flt_count;
static bool ipa_flt_pipe_open;
static bool ipa_flt_notified;

static __maybe_unused u8 *ipa_flt_w8(u8 *p, u8 v)
{
	*p = v;
	return p + 1;
}

static __maybe_unused u8 *ipa_flt_w16(u8 *p, u16 v)
{
	put_unaligned_le16(v, p);
	return p + 2;
}

static u8 *ipa_flt_w32(u8 *p, u32 v)
{
	put_unaligned_le32(v, p);
	return p + 4;
}

static __maybe_unused u8 *ipa_flt_pad(u8 *p)
{
	while ((uintptr_t)p & 3)
		*p++ = 0;
	return p;
}

static u32 ipa_flt_bad;

static __maybe_unused u8 *ipa_flt_eq(u8 *p, const struct ipa_flt_rule *r, u16 *bits)
{
	u32 n, i;

	*bits = 0;
	if (r->tos_eq_present) {
		p = ipa_flt_pad(ipa_flt_w8(p, r->tos_eq));
		*bits |= 1u << 0;
	}
	if (r->protocol_eq_present) {
		p = ipa_flt_pad(ipa_flt_w8(p, r->protocol_eq));
		*bits |= 1u << 1;
	}
	n = min_t(u32, r->num_offset_meq_32, IPA_FLT_MEQ32);
	for (i = 0; i < n; i++) {
		p = ipa_flt_w8(p, r->offset_meq_32[i].offset);
		p = ipa_flt_w32(p, r->offset_meq_32[i].mask);
		p = ipa_flt_w32(p, r->offset_meq_32[i].value);
		p = ipa_flt_pad(p);
		*bits |= 1u << (2 + i);
	}
	n = min_t(u32, r->num_ihl_offset_range_16, IPA_FLT_EQ16);
	for (i = 0; i < n; i++) {
		p = ipa_flt_w8(p, r->ihl_offset_range_16[i].offset);
		p = ipa_flt_w16(p, r->ihl_offset_range_16[i].range_high);
		p = ipa_flt_w16(p, r->ihl_offset_range_16[i].range_low);
		p = ipa_flt_pad(p);
		*bits |= 1u << (4 + i);
	}
	if (r->ihl_offset_eq_16_present) {
		p = ipa_flt_w8(p, r->ihl_offset_eq_16.offset);
		p = ipa_flt_w16(p, r->ihl_offset_eq_16.value);
		p = ipa_flt_pad(p);
		*bits |= 1u << 6;
	}
	if (r->ihl_offset_eq_32_present) {
		p = ipa_flt_w8(p, r->ihl_offset_eq_32.offset);
		p = ipa_flt_w32(p, r->ihl_offset_eq_32.value);
		p = ipa_flt_pad(p);
		*bits |= 1u << 7;
	}
	if (r->num_ihl_offset_meq_32) {
		p = ipa_flt_w8(p, r->ihl_offset_meq_32[0].offset);
		p = ipa_flt_w32(p, r->ihl_offset_meq_32[0].mask);
		p = ipa_flt_w32(p, r->ihl_offset_meq_32[0].value);
		p = ipa_flt_pad(p);
		*bits |= 1u << 8;
	}
	n = min_t(u32, r->num_offset_meq_128, IPA_FLT_MEQ128);
	for (i = 0; i < n; i++) {
		u32 b;

		p = ipa_flt_w8(p, r->offset_meq_128[i].offset);
		for (b = 0; b < 16; b++)
			p = ipa_flt_w8(p, r->offset_meq_128[i].mask[b]);
		for (b = 0; b < 16; b++)
			p = ipa_flt_w8(p, r->offset_meq_128[i].value[b]);
		p = ipa_flt_pad(p);
		*bits |= 1u << (9 + i);
	}
	if (r->tc_eq_present) {
		p = ipa_flt_pad(ipa_flt_w8(p, r->tc_eq));
		*bits |= 1u << 11;
	}
	if (r->flow_eq_present) {
		p = ipa_flt_pad(ipa_flt_w32(p, r->flow_eq));
		*bits |= 1u << 12;
	}
	if (r->num_ihl_offset_meq_32 > 1) {
		p = ipa_flt_w8(p, r->ihl_offset_meq_32[1].offset);
		p = ipa_flt_w32(p, r->ihl_offset_meq_32[1].mask);
		p = ipa_flt_w32(p, r->ihl_offset_meq_32[1].value);
		p = ipa_flt_pad(p);
		*bits |= 1u << 13;
	}
	if (r->metadata_meq32_present) {
		p = ipa_flt_w8(p, r->metadata_meq32.offset);
		p = ipa_flt_w32(p, r->metadata_meq32.mask);
		p = ipa_flt_w32(p, r->metadata_meq32.value);
		p = ipa_flt_pad(p);
		*bits |= 1u << 14;
	}
	if (r->ipv4_frag_eq_present) {
		p = ipa_flt_pad(p);
		*bits |= 1u << 15;
	}
	return p;
}

static __maybe_unused u8 *ipa_flt_one(u8 *p, const struct ipa_flt_saved *rule)
{
	const struct ipa_flt_rule *r = &rule->spec.filter_rule;
	u32 rt = rule->spec.is_routing_table_index_valid ?
		rule->spec.route_table_index : 0;
	u16 bits = 0;
	u8 *hdr = p;
	u32 word;

	p = ipa_flt_w32(p, 0);
	p = ipa_flt_eq(p, r, &bits);
	/* Downstream uses the modem's bitmap as en_rule as is. */
	if (bits != r->rule_eq_bitmap)
		ipa_flt_bad++;
	word = r->rule_eq_bitmap;
	word |= (rule->spec.filter_action & 0x1f) << 16;
	word |= (rt & 0x1f) << 21;
	word |= 1u << 26;
	put_unaligned_le32(word, hdr);
	return p;
}

static int ipa_flt_blob(const struct ipa_flt_saved *rules, u32 count, bool v6,
			void **out, size_t *len)
{
	u8 *buf, *p;
	u32 i;
	size_t cap = 256 + count * 128;

	*out = NULL;
	*len = 0;
	buf = kzalloc(cap, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	p = buf;
	for (i = 0; i < count; i++) {
		if (rules[i].v6 != v6)
			continue;
		if (p + 128 > buf + cap) {
			kfree(buf);
			return -ENOSPC;
		}
		p = ipa_flt_one(p, &rules[i]);
	}
	if (p == buf) {
		kfree(buf);
		return 0;
	}
	p = ipa_flt_w32(p, 0);
	*len = p - buf;
	*out = buf;
	return 0;
}

/* IPv6 rules written into the v6 slot reset the call. The held
 * call that stayed up had those rules in the v4 table only, and
 * the v6 slot left as the empty rule. Program v4 only.
 */
static int ipa_flt_program(struct ipa *ipa)
{
	struct ipa_endpoint *tx;
	void *v4 = NULL;
	size_t v4_len = 0;
	void *v6 = NULL;
	size_t v6_len = 0;
	int ret;

	/* The modem sent INSTALL_FILTER, which in downstream rmnet_ipa
	 * (wwan_add_ul_flt_rule_to_ipa) means: install these uplink rules
	 * on the AP producer pipe. It never writes that slot itself here.
	 * The earlier "an AP write resets the call" result was taken while
	 * every immediate command was dropped and the system header table
	 * was unset.
	 */
	ret = ipa_wan_mux_register(ipa);
	if (ret)
		dev_err(&ipa->pdev->dev, "mux route error %d\n", ret);

	tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	if (!tx)
		return -ENODEV;
	ipa_flt_bad = 0;
	ret = ipa_flt_blob(ipa_flt_saved, ipa_flt_count, false, &v4, &v4_len);
	if (ret)
		return ret;
	ret = ipa_flt_blob(ipa_flt_saved, ipa_flt_count, true, &v6, &v6_len);
	if (ret) {
		kfree(v4);
		return ret;
	}
	if (ipa_flt_bad)
		dev_info(&ipa->pdev->dev, "IPA filter bitmap mismatch %u\n",
			 ipa_flt_bad);
	ret = ipa_filter_endpoint_rules(ipa, tx->endpoint_id,
					v4, v4_len, v6, v6_len);
	kfree(v4);
	kfree(v6);
	if (!ret)
		ipa_route_log_slots(ipa);
	return ret;
}

static int ipa_flt_notify(struct ipa *ipa)
{
	struct ipa_flt_notify_req req = { };
	struct ipa_flt_notify_resp resp;
	struct ipa_endpoint *tx;
	struct qmi_txn txn;
	unsigned long timeout = msecs_to_jiffies(1000);
	u32 i;
	int ret;

	if (!ipa_flt_count || !ipa->qmi.modem_ready)
		return 0;
	tx = ipa->name_map[IPA_ENDPOINT_AP_MODEM_TX];
	if (!tx)
		return -ENODEV;
	req.source_pipe_index = tx->endpoint_id;
	req.filter_index_list_len = ipa_flt_count;
	for (i = 0; i < ipa_flt_count; i++) {
		req.filter_index_list[i].filter_handle = ipa_flt_saved[i].handle;
		req.filter_index_list[i].filter_index = ipa_flt_saved[i].index;
	}
	ret = qmi_txn_init(&ipa->qmi.client_handle, &txn,
			   ipa_flt_notify_resp_ei, &resp);
	if (ret < 0)
		return ret;
	ret = qmi_send_request(&ipa->qmi.client_handle, &ipa->qmi.modem_sq,
			       &txn, 0x24, 2048, ipa_flt_notify_req_ei, &req);
	if (ret) {
		qmi_txn_cancel(&txn);
	} else {
		ret = qmi_txn_wait(&txn, timeout);
		if (ret < 0)
			dev_err(&ipa->pdev->dev,
				"IPA filter notify pipe %u rules %u error %d\n",
				req.source_pipe_index, ipa_flt_count, ret);
		else
			ipa_flt_notified = true;
	}
	if (ret >= 0)
		dev_info(&ipa->pdev->dev,
			 "IPA filter notify pipe %u rules %u result %u\n",
			 req.source_pipe_index, ipa_flt_count, resp.rsp.result);
	return ret < 0 ? ret : 0;
}

static void ipa_flt_store(struct ipa *ipa, const struct ipa_install_filter_req *req)
{
	u32 n, i, v4 = 0, v6 = 0;

	n = req->filter_spec_list_valid ? req->filter_spec_list_len : 0;
	if (n > IPA_FLT_KEEP)
		n = IPA_FLT_KEEP;
	ipa_flt_count = n;
	ipa_flt_notified = false;
	for (i = 0; i < n; i++) {
		struct ipa_flt_saved *s = &ipa_flt_saved[i];
		/* This modem sends 0 for IPv4 and 1 for IPv6. */
		bool is_v6 = req->filter_spec_list[i].ip_type != 0;

		s->spec = req->filter_spec_list[i];
		s->handle = IPA_FLT_HANDLE0 + i;
		/* Each family's rules go in that family's table; the
		 * index is the rule's position in it.
		 */
		s->v6 = is_v6;
		s->index = is_v6 ? v6 : v4;
		if (is_v6)
			v6++;
		else
			v4++;
		dev_info(&ipa->pdev->dev,
			 "IPA filter %u ip %u action %u rt %u mux %u meta %u/%x/%x bitmap %x\n",
			 i, s->spec.ip_type, s->spec.filter_action,
			 s->spec.is_routing_table_index_valid ?
			 s->spec.route_table_index : 0,
			 s->spec.is_mux_id_valid ? s->spec.mux_id : 0,
			 s->spec.filter_rule.metadata_meq32_present,
			 s->spec.filter_rule.metadata_meq32.mask,
			 s->spec.filter_rule.metadata_meq32.value,
			 s->spec.filter_rule.rule_eq_bitmap);
	}
	dev_info(&ipa->pdev->dev,
		 "IPA filters kept %u modem v4 %u v6 %u req pipe %u\n",
		 n, v4, v6,
		 req->source_pipe_index_valid ? req->source_pipe_index : 0);
}

void ipa_qmi_install_filter(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			    struct qmi_txn *txn, const void *decoded)
{
	const struct ipa_install_filter_req *req = decoded;
	struct ipa_flt_install_resp resp = { };
	struct ipa_qmi *ipa_qmi = container_of(qmi, struct ipa_qmi, server_handle);
	struct ipa *ipa = container_of(ipa_qmi, struct ipa, qmi);
	u32 i, n;
	int ret;

	/* The modem owns the filter tables from here. Mark it before the
	 * reply, so no transmit or open path rewrites them while the
	 * modem is installing its rules.
	 */
	ipa_flt_modem_take();

	mutex_lock(&ipa_flt_lock);
	ipa_flt_store(ipa, req);
	n = ipa_flt_count;
	resp.rsp.result = QMI_RESULT_SUCCESS_V01;
	resp.rsp.error = QMI_ERR_NONE_V01;
	if (n) {
		resp.filter_handle_list_valid = 1;
		resp.filter_handle_list_len = n;
		for (i = 0; i < n; i++) {
			resp.filter_handle_list[i].filter_spec_identifier =
				ipa_flt_saved[i].spec.filter_spec_identifier;
			resp.filter_handle_list[i].filter_handle =
				ipa_flt_saved[i].handle;
		}
	}
	mutex_unlock(&ipa_flt_lock);

	ret = qmi_send_response(qmi, sq, txn, 0x23, 2048,
				ipa_flt_install_resp_ei, &resp);
	if (ret)
		dev_err(&ipa->pdev->dev, "IPA filter response error %d\n", ret);

	mutex_lock(&ipa_flt_lock);
	ret = ipa_flt_program(ipa);
	if (ret)
		dev_err(&ipa->pdev->dev, "IPA filter program error %d\n", ret);
	else if (ipa_flt_pipe_open)
		ipa_flt_notify(ipa);
	mutex_unlock(&ipa_flt_lock);
	ipa_wan_path(ipa);
	ipa_note_filter_sram(ipa);
}

void ipa_qmi_filter_pipe_opened(struct ipa *ipa)
{
	mutex_lock(&ipa_flt_lock);
	ipa_flt_pipe_open = true;
	if (ipa_flt_count && !ipa_flt_notified) {
		if (!ipa_flt_program(ipa))
			ipa_flt_notify(ipa);
	}
	mutex_unlock(&ipa_flt_lock);
}

void ipa_qmi_filter_pipe_closed(struct ipa *ipa)
{
	mutex_lock(&ipa_flt_lock);
	ipa_flt_pipe_open = false;
	ipa_flt_notified = false;
	mutex_unlock(&ipa_flt_lock);
}
