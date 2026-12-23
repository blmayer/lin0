/* Open the USIM and put the modem online, then read the serving system.
 *
 *   tcc -B /lib/tcc -I/include -O2 -o /bin/qmi-online /src/qmi-online.c
 *   /bin/qmi-online
 *
 * UIM 0x0038 Change Provisioning Session, sent to service 11:
 *   TLV 0x01: session type 0 (primary GW), activate 1
 *   TLV 0x10: slot, then the USIM AID with a length byte
 * DMS 0x002e Set Operating Mode, sent to service 2:
 *   TLV 0x01: mode 0 (online)
 * NAS 0x0024 Get Serving System, sent to service 3, is only a read.
 *
 * "qmi-online panel" only reads: it prints key=value lines for the status
 * screen (/run/modem.status): reg, radio, operator from Get Serving
 * System, and rssi/rsrq/rsrp/snr from NAS 0x004f Get Signal Info.
 */
#include <errno.h>
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define QMI_REQUEST  0
#define QMI_RESPONSE 2

struct qmi_hdr {
	uint8_t type;
	uint16_t txn;
	uint16_t msg;
	uint16_t len;
} __attribute__((packed));

static uint8_t usim_aid[16];
static int have_aid;

static int load_aid(void)
{
	FILE *f;
	char line[128], hex[64];
	int i;

	f = fopen("/etc/modem", "r");
	if (!f) {
		fprintf(stderr, "qmi-online: open /etc/modem: %s\n", strerror(errno));
		return -1;
	}
	hex[0] = 0;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "aid ", 4) && strncmp(line, "aid\t", 4))
			continue;
		if (sscanf(line + 4, "%63s", hex) == 1)
			break;
	}
	fclose(f);
	if (strlen(hex) != 32) {
		fprintf(stderr, "qmi-online: /etc/modem needs aid as 32 hex digits\n");
		return -1;
	}
	for (i = 0; i < 16; i++) {
		unsigned v;
		if (sscanf(hex + i * 2, "%2x", &v) != 1)
			return -1;
		usim_aid[i] = (uint8_t)v;
	}
	have_aid = 1;
	return 0;
}

static uint32_t ld32(const void *p)
{
	uint32_t v;
	memcpy(&v, p, 4);
	return v;
}

static uint16_t ru16(const uint8_t *p)
{
	return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t ru32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static const char *qmi_error(uint16_t e)
{
	switch (e) {
	case 0: return "none";
	case 1: return "malformed-message";
	case 3: return "internal";
	case 11: return "invalid-pin";
	case 12: return "incorrect-pin";
	case 16: return "not-provisioned";
	case 17: return "missing-argument";
	case 41: return "invalid-id";
	case 90: return "incompatible-state";
	case 94: return "not-supported";
	default: return "unknown";
	}
}

static const char *op_mode(uint8_t m)
{
	switch (m) {
	case 0: return "online";
	case 1: return "low-power";
	case 2: return "factory-test";
	case 3: return "offline";
	case 4: return "resetting";
	case 5: return "shutting-down";
	case 6: return "persistent-low-power";
	case 7: return "mode-only-low-power";
	default: return "unknown";
	}
}

static const char *reg_state(uint8_t s)
{
	switch (s) {
	case 0: return "not-registered";
	case 1: return "registered";
	case 2: return "searching";
	case 3: return "denied";
	case 4: return "unknown";
	default: return "unknown";
	}
}

static const char *attach_state(uint8_t s)
{
	switch (s) {
	case 0: return "unknown";
	case 1: return "attached";
	case 2: return "detached";
	default: return "unknown";
	}
}

static const char *radio_name(uint8_t r)
{
	switch (r) {
	case 0: return "none";
	case 1: return "cdma-1x";
	case 2: return "cdma-evdo";
	case 4: return "gsm";
	case 5: return "umts";
	case 8: return "lte";
	case 9: return "td-scdma";
	case 12: return "5gnr";
	case 0xff: return "unknown";
	default: return "other";
	}
}

static void set_timeout(int sock, int sec)
{
	struct timeval tv;
	tv.tv_sec = sec;
	tv.tv_usec = 0;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
}

static int lookup(int sock, uint32_t want, uint32_t *node, uint32_t *port)
{
	struct sockaddr_qrtr sq;
	struct qrtr_ctrl_pkt pkt;
	socklen_t sl = sizeof(sq);
	uint8_t buf[4096];
	int found = 0;

	set_timeout(sock, 1);
	if (getsockname(sock, (void *)&sq, &sl) || sq.sq_family != AF_QIPCRTR)
		return -1;
	memset(&pkt, 0, sizeof(pkt));
	pkt.cmd = QRTR_TYPE_NEW_LOOKUP;
	sq.sq_port = QRTR_PORT_CTRL;
	if (sendto(sock, &pkt, sizeof(pkt), 0, (void *)&sq, sizeof(sq)) < 0)
		return -1;

	for (;;) {
		struct sockaddr_qrtr from;
		socklen_t fl = sizeof(from);
		int n = recvfrom(sock, buf, sizeof(buf), 0, (void *)&from, &fl);
		uint32_t service, instance;
		if (n < 0)
			break;
		if (from.sq_port != QRTR_PORT_CTRL || n < (int)sizeof(pkt))
			continue;
		memcpy(&pkt, buf, sizeof(pkt));
		if (ld32(&pkt.cmd) != QRTR_TYPE_NEW_SERVER)
			continue;
		service = ld32(&pkt.server.service);
		instance = ld32(&pkt.server.instance) >> 8;
		if (!service && !instance &&
		    !ld32(&pkt.server.node) && !ld32(&pkt.server.port))
			break;
		if (service == want && !found) {
			*node = ld32(&pkt.server.node);
			*port = ld32(&pkt.server.port);
			found = 1;
			printf("service %u at node %u port %u\n", want, *node, *port);
		}
	}
	return found ? 0 : -1;
}

/* Send one QMI request. On a matching reply, copy it to out and return its size.
 * Return -1 when the modem does not answer. */
static int transact(int sock, uint32_t node, uint32_t port, uint16_t txn,
		    uint16_t msg, const uint8_t *body, int body_len,
		    uint8_t *out, int out_cap)
{
	uint8_t buf[512];
	struct qmi_hdr hdr;
	struct sockaddr_qrtr sq;
	int i;

	if ((int)sizeof(hdr) + body_len > (int)sizeof(buf))
		return -1;
	memset(&hdr, 0, sizeof(hdr));
	hdr.type = QMI_REQUEST;
	hdr.txn = txn;
	hdr.msg = msg;
	hdr.len = (uint16_t)body_len;
	memcpy(buf, &hdr, sizeof(hdr));
	if (body_len)
		memcpy(buf + sizeof(hdr), body, body_len);

	memset(&sq, 0, sizeof(sq));
	sq.sq_family = AF_QIPCRTR;
	sq.sq_node = node;
	sq.sq_port = port;
	if (sendto(sock, buf, sizeof(hdr) + body_len, 0, (void *)&sq, sizeof(sq)) < 0)
		return -1;

	for (i = 0; i < 20; i++) {
		struct sockaddr_qrtr from;
		socklen_t fl = sizeof(from);
		struct qmi_hdr rh;
		int n = recvfrom(sock, out, out_cap, 0, (void *)&from, &fl);
		if (n < 0)
			return -1;
		if (from.sq_node != node || from.sq_port != port)
			continue;
		if (n < (int)sizeof(rh))
			continue;
		memcpy(&rh, out, sizeof(rh));
		if (rh.type == QMI_RESPONSE && rh.txn == txn && rh.msg == msg)
			return n;
	}
	return -1;
}

/* Result TLV 0x02 is two little-endian uint16s: result, then error.
 * Return 0 on success, 1 on a QMI failure, -1 when the TLV is missing. */
static int result_of(const uint8_t *buf, int n, uint16_t *err)
{
	const uint8_t *p;
	const uint8_t *end;

	*err = 0;
	if (n < (int)sizeof(struct qmi_hdr))
		return -1;
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			return -1;
		if (type == 0x02 && ln >= 4) {
			if (ru16(p) == 0)
				return 0;
			*err = ru16(p + 2);
			return 1;
		}
		p += ln;
	}
	return -1;
}

static int put_tlv(uint8_t *dst, uint8_t type, const uint8_t *v, int n)
{
	dst[0] = type;
	dst[1] = (uint8_t)(n & 0xff);
	dst[2] = (uint8_t)((n >> 8) & 0xff);
	memcpy(dst + 3, v, n);
	return 3 + n;
}

static int say_result(const char *what, const uint8_t *buf, int n)
{
	uint16_t err = 0;
	int rc;

	if (n < 0) {
		printf("%s: no response\n", what);
		return -1;
	}
	rc = result_of(buf, n, &err);
	if (rc == 0) {
		printf("%s: success\n", what);
		return 0;
	}
	if (rc == 1) {
		printf("%s: failed, %s (%u)\n", what, qmi_error(err), err);
		return 1;
	}
	printf("%s: reply had no result\n", what);
	return -1;
}

static int change_session(int sock, uint32_t node, uint32_t port,
			  uint16_t *txn, uint8_t slot)
{
	uint8_t body[64];
	uint8_t session[2];
	uint8_t app[18];
	uint8_t reply[512];
	char what[64];
	int n, rn;

	session[0] = 0;
	session[1] = 1;
	app[0] = slot;
	app[1] = 16;
	memcpy(app + 2, usim_aid, 16);
	n = put_tlv(body, 0x01, session, 2);
	n += put_tlv(body + n, 0x10, app, 18);

	set_timeout(sock, 8);
	rn = transact(sock, node, port, (*txn)++, 0x0038, body, n, reply, sizeof(reply));
	snprintf(what, sizeof(what), "change-provisioning-session slot %u", slot);
	return say_result(what, reply, rn);
}

static int set_mode(int sock, uint32_t node, uint32_t port,
		    uint16_t *txn, uint8_t mode)
{
	uint8_t body[8];
	uint8_t reply[512];
	char what[64];
	int n, rn;

	n = put_tlv(body, 0x01, &mode, 1);
	set_timeout(sock, 10);
	rn = transact(sock, node, port, (*txn)++, 0x002e, body, n, reply, sizeof(reply));
	snprintf(what, sizeof(what), "set-operating-mode %s", op_mode(mode));
	return say_result(what, reply, rn);
}

static void print_mode(const uint8_t *buf, int n)
{
	const uint8_t *p;
	const uint8_t *end;
	uint16_t err = 0;
	int rc = say_result("operating-mode", buf, n);

	if (rc != 0)
		return;
	(void)err;
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			return;
		if (type == 0x01 && ln >= 1)
			printf("  mode: %s (%u)\n", op_mode(p[0]), p[0]);
		else if (type == 0x10 && ln >= 2)
			printf("  offline-reason: %u\n", ru16(p));
		else if (type == 0x11 && ln >= 1)
			printf("  hardware-restricted: %u\n", p[0]);
		p += ln;
	}
}

static void print_serving(const uint8_t *buf, int n)
{
	const uint8_t *p;
	const uint8_t *end;
	uint16_t err = 0;
	int rc;
	int has_reg = 0, has_plmn = 0, has_tac = 0, has_cid = 0, has_pcs = 0;
	uint8_t reg = 0, cs = 0, ps = 0, net = 0, pcs = 0;
	uint8_t radios[4];
	uint8_t nradio = 0;
	uint16_t mcc = 0, mnc = 0, tac = 0;
	uint32_t cid = 0;
	char desc[48];
	unsigned i;

	desc[0] = 0;
	rc = result_of(buf, n, &err);
	if (n < 0) {
		printf("serving-system: no response\n");
		return;
	}
	if (rc == 1) {
		printf("serving-system: failed, %s (%u)\n", qmi_error(err), err);
		return;
	}
	if (rc != 0) {
		printf("serving-system: reply had no result\n");
		return;
	}
	p = buf + sizeof(struct qmi_hdr);
	end = buf + n;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		const uint8_t *v;
		p += 3;
		if (p + ln > end)
			break;
		v = p;
		p += ln;
		if (type == 0x01 && ln >= 5) {
			uint8_t nr;
			reg = v[0];
			cs = v[1];
			ps = v[2];
			net = v[3];
			nr = v[4];
			if (nr > 4)
				nr = 4;
			if (5 + nr <= ln) {
				nradio = nr;
				memcpy(radios, v + 5, nr);
			}
			has_reg = 1;
		} else if (type == 0x12 && ln >= 4) {
			uint16_t k;
			mcc = ru16(v);
			mnc = ru16(v + 2);
			desc[0] = 0;
			if (ln >= 5) {
				uint8_t sl = v[4];
				const uint8_t *s = v + 5;
				uint16_t avail = (uint16_t)(ln - 5);
				if (sl > avail)
					sl = (uint8_t)avail;
				for (k = 0; k < sl && k + 1 < sizeof(desc); k++) {
					if (s[k] == 0 || s[k] < 0x20 || s[k] > 0x7e)
						break;
					desc[k] = (char)s[k];
				}
				desc[k] = 0;
			}
			has_plmn = 1;
		} else if (type == 0x24 && ln >= 2) {
			tac = ru16(v);
			has_tac = 1;
		} else if (type == 0x1d && ln >= 4) {
			cid = ru32(v);
			has_cid = 1;
		} else if (type == 0x27 && ln >= 5) {
			pcs = v[4];
			has_pcs = 1;
		}
	}
	if (!has_reg) {
		printf("serving-system: success, no serving-system TLV\n");
		return;
	}
	printf("serving-system: %s, cs %s, ps %s",
		reg_state(reg), attach_state(cs), attach_state(ps));
	if (nradio) {
		printf(", rat");
		for (i = 0; i < nradio; i++)
			printf(" %s", radio_name(radios[i]));
	}
	if (has_plmn) {
		if (has_pcs && pcs)
			printf(", plmn %u-%03u", mcc, mnc);
		else
			printf(", plmn %u-%u", mcc, mnc);
		if (desc[0])
			printf(" \"%s\"", desc);
	}
	if (has_tac)
		printf(", tac %u", tac);
	if (has_cid)
		printf(", cid %u", cid);
	printf("\n");
	(void)net;
}

static int read_back(int sock, uint32_t *dms_node, uint32_t *dms_port, uint16_t *txn)
{
	uint32_t nas_node = 0, nas_port = 0;
	uint8_t reply[1024];
	int i, rn;

	if (lookup(sock, 2, dms_node, dms_port)) {
		fprintf(stderr, "DMS service 2 disappeared\n");
		return 1;
	}
	set_timeout(sock, 8);
	rn = transact(sock, *dms_node, *dms_port, (*txn)++, 0x002d, NULL, 0, reply, sizeof(reply));
	print_mode(reply, rn);

	if (lookup(sock, 3, &nas_node, &nas_port)) {
		fprintf(stderr, "NAS service 3 not found\n");
		return 1;
	}
	for (i = 0; i < 6; i++) {
		if (i)
			sleep(4);
		set_timeout(sock, 8);
		rn = transact(sock, nas_node, nas_port, (*txn)++, 0x0024,
			      NULL, 0, reply, sizeof(reply));
		print_serving(reply, rn);
		if (rn >= (int)sizeof(struct qmi_hdr) + 4) {
			const uint8_t *p = reply + sizeof(struct qmi_hdr);
			const uint8_t *end = reply + rn;
			while (p + 3 <= end) {
				uint8_t type = p[0];
				uint16_t ln = ru16(p + 1);
				p += 3;
				if (p + ln > end)
					break;
				if (type == 0x01 && ln >= 1 && (p[0] == 1 || p[0] == 3))
					return 0;
				p += ln;
			}
		}
	}
	return 0;
}

static const uint8_t *tlv_find(const uint8_t *buf, int n, uint8_t want, uint16_t *len)
{
	const uint8_t *p = buf + sizeof(struct qmi_hdr);
	const uint8_t *end = buf + n;

	if (n < (int)sizeof(struct qmi_hdr))
		return NULL;
	while (p + 3 <= end) {
		uint8_t type = p[0];
		uint16_t ln = ru16(p + 1);
		p += 3;
		if (p + ln > end)
			return NULL;
		if (type == want) {
			*len = ln;
			return p;
		}
		p += ln;
	}
	return NULL;
}

static int panel(int sock)
{
	uint32_t nas_node = 0, nas_port = 0;
	uint8_t reply[1024];
	const uint8_t *v;
	uint16_t ln, err = 0;
	uint16_t txn = 1;
	int rn;

	if (lookup(sock, 3, &nas_node, &nas_port))
		return 1;
	set_timeout(sock, 5);
	rn = transact(sock, nas_node, nas_port, txn++, 0x0024, NULL, 0, reply, sizeof(reply));
	if (rn > 0 && result_of(reply, rn, &err) == 0) {
		v = tlv_find(reply, rn, 0x01, &ln);
		if (v && ln >= 5) {
			printf("reg=%s\n", v[0] == 1 ? (v[2] == 1 ? "attached" : "registered") : reg_state(v[0]));
			if (v[4] && 5u + v[4] <= ln)
				printf("radio=%s\n", radio_name(v[5]));
		}
		v = tlv_find(reply, rn, 0x12, &ln);
		if (v && ln >= 5) {
			char desc[33];
			unsigned k, sl = v[4];
			if (sl > ln - 5u)
				sl = ln - 5u;
			for (k = 0; k < sl && k < sizeof(desc) - 1; k++) {
				if (v[5 + k] < 0x20 || v[5 + k] > 0x7e)
					break;
				desc[k] = (char)v[5 + k];
			}
			desc[k] = 0;
			if (desc[0])
				printf("operator=%s\n", desc);
			else
				printf("operator=%u-%02u\n", ru16(v), ru16(v + 2));
		}
	}
	set_timeout(sock, 5);
	rn = transact(sock, nas_node, nas_port, txn++, 0x004f, NULL, 0, reply, sizeof(reply));
	if (rn > 0 && result_of(reply, rn, &err) == 0) {
		/* 0x14 LTE: rssi s8, rsrq s8, rsrp s16, snr s16 (0.1 dB) */
		v = tlv_find(reply, rn, 0x14, &ln);
		if (v && ln >= 6) {
			int16_t rsrp = (int16_t)ru16(v + 2);
			printf("rssi=%d\nrsrq=%d\nrsrp=%d\n", (int8_t)v[0], (int8_t)v[1], rsrp);
			printf("snr=%d\n", (int16_t)ru16(v + 4) / 10);
			return 0;
		}
		/* 0x13 WCDMA: rssi s8, ecio s16; 0x12 GSM: rssi s8 */
		v = tlv_find(reply, rn, 0x13, &ln);
		if (!v)
			v = tlv_find(reply, rn, 0x12, &ln);
		if (v && ln >= 1)
			printf("rssi=%d\n", (int8_t)v[0]);
	}
	return 0;
}

int main(int argc, char **argv)
{
	uint32_t uim_node = 0, uim_port = 0;
	uint32_t dms_node = 0, dms_port = 0;
	uint16_t txn = 1;
	int sock, rc;
	int online_only = argc > 1 && strcmp(argv[1], "online") == 0;
	int once = argc > 1 && strcmp(argv[1], "once") == 0;
	int status_only = argc > 1 && strcmp(argv[1], "status") == 0;

	sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (sock < 0) {
		perror("socket AF_QIPCRTR");
		return 1;
	}
	if (argc > 1 && strcmp(argv[1], "panel") == 0) {
		rc = panel(sock);
		close(sock);
		return rc;
	}
	if (!online_only && lookup(sock, 11, &uim_node, &uim_port)) {
		fprintf(stderr, "UIM service 11 not found\n");
		return 1;
	}
	if (lookup(sock, 2, &dms_node, &dms_port)) {
		fprintf(stderr, "DMS service 2 not found\n");
		return 1;
	}
	if (status_only) {
		uint32_t nas_node = 0, nas_port = 0;
		uint8_t reply[1024];
		int rn;

		set_timeout(sock, 8);
		rn = transact(sock, dms_node, dms_port, txn++, 0x002d, NULL, 0, reply, sizeof(reply));
		print_mode(reply, rn);
		if (lookup(sock, 3, &nas_node, &nas_port)) {
			fprintf(stderr, "NAS service 3 not found\n");
			close(sock);
			return 1;
		}
		set_timeout(sock, 8);
		rn = transact(sock, nas_node, nas_port, txn++, 0x0024, NULL, 0, reply, sizeof(reply));
		print_serving(reply, rn);
		close(sock);
		return 0;
	}
	if (online_only) {
		rc = set_mode(sock, dms_node, dms_port, &txn, 0);
		read_back(sock, &dms_node, &dms_port, &txn);
		close(sock);
		return rc == 0 ? 0 : 1;
	}
	if (!have_aid && load_aid()) {
		close(sock);
		return 1;
	}
	if (once) {
		uint8_t reply[1024];
		int rn;

		printf("before any mode change:\n");
		set_timeout(sock, 8);
		rn = transact(sock, dms_node, dms_port, txn++, 0x002d, NULL, 0, reply, sizeof(reply));
		print_mode(reply, rn);
		rc = change_session(sock, uim_node, uim_port, &txn, 1);
		if (rc != 0)
			change_session(sock, uim_node, uim_port, &txn, 0);
		rc = set_mode(sock, dms_node, dms_port, &txn, 0);
		read_back(sock, &dms_node, &dms_port, &txn);
		close(sock);
		return rc == 0 ? 0 : 1;
	}

	rc = change_session(sock, uim_node, uim_port, &txn, 1);
	if (rc != 0)
		change_session(sock, uim_node, uim_port, &txn, 0);

	rc = set_mode(sock, dms_node, dms_port, &txn, 0);
	if (rc != 0) {
		set_mode(sock, dms_node, dms_port, &txn, 1);
		set_mode(sock, dms_node, dms_port, &txn, 0);
	}

	read_back(sock, &dms_node, &dms_port, &txn);
	close(sock);
	return 0;
}
