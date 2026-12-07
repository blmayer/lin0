/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _IPA_QMI_FILTER_H_
#define _IPA_QMI_FILTER_H_

#include <linux/soc/qcom/qmi.h>

struct ipa;
struct qmi_handle;
struct sockaddr_qrtr;
struct qmi_txn;

#define IPA_FLT_DECODE	64
#define IPA_FLT_EQ16	2
#define IPA_FLT_MEQ32	2
#define IPA_FLT_MEQ128	2

struct ipa_flt_range16 {
	u8 offset;
	u16 range_low;
	u16 range_high;
};

struct ipa_flt_meq32 {
	u8 offset;
	u32 mask;
	u32 value;
};

struct ipa_flt_eq16 {
	u8 offset;
	u16 value;
};

struct ipa_flt_eq32 {
	u8 offset;
	u32 value;
};

struct ipa_flt_meq128 {
	u8 offset;
	u8 mask[16];
	u8 value[16];
};

struct ipa_flt_rule {
	u16 rule_eq_bitmap;
	u8 tos_eq_present;
	u8 tos_eq;
	u8 protocol_eq_present;
	u8 protocol_eq;
	u8 num_ihl_offset_range_16;
	struct ipa_flt_range16 ihl_offset_range_16[IPA_FLT_EQ16];
	u8 num_offset_meq_32;
	struct ipa_flt_meq32 offset_meq_32[IPA_FLT_MEQ32];
	u8 tc_eq_present;
	u8 tc_eq;
	u8 flow_eq_present;
	u32 flow_eq;
	u8 ihl_offset_eq_16_present;
	struct ipa_flt_eq16 ihl_offset_eq_16;
	u8 ihl_offset_eq_32_present;
	struct ipa_flt_eq32 ihl_offset_eq_32;
	u8 num_ihl_offset_meq_32;
	struct ipa_flt_meq32 ihl_offset_meq_32[IPA_FLT_MEQ32];
	u8 num_offset_meq_128;
	struct ipa_flt_meq128 offset_meq_128[IPA_FLT_MEQ128];
	u8 metadata_meq32_present;
	struct ipa_flt_meq32 metadata_meq32;
	u8 ipv4_frag_eq_present;
};

struct ipa_flt_spec {
	u32 filter_spec_identifier;
	u32 ip_type;
	struct ipa_flt_rule filter_rule;
	u32 filter_action;
	u8 is_routing_table_index_valid;
	u32 route_table_index;
	u8 is_mux_id_valid;
	u32 mux_id;
};

struct ipa_install_filter_req {
	u8 filter_spec_list_valid;
	u32 filter_spec_list_len;
	struct ipa_flt_spec filter_spec_list[IPA_FLT_DECODE];
	u8 source_pipe_index_valid;
	u32 source_pipe_index;
	u8 num_ipv4_filters_valid;
	u32 num_ipv4_filters;
	u8 num_ipv6_filters_valid;
	u32 num_ipv6_filters;
	u8 xlat_filter_indices_list_valid;
	u32 xlat_filter_indices_list_len;
	u32 xlat_filter_indices_list[IPA_FLT_DECODE];
};

extern const struct qmi_elem_info ipa_install_filter_req_ei[];

void ipa_qmi_install_filter(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			    struct qmi_txn *txn, const void *decoded);
void ipa_qmi_filter_pipe_opened(struct ipa *ipa);
void ipa_qmi_filter_pipe_closed(struct ipa *ipa);

#endif /* _IPA_QMI_FILTER_H_ */
