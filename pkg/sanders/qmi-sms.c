/* SMS over QMI WMS (service 5) on QRTR.
 *
 *   tcc -B/lib/tcc -I/include -O2 -o /bin/qmi-sms /src/qmi-sms.c
 *   qmi-sms list              print every message on the SIM and modem
 *   qmi-sms fetch DIR         save received messages under DIR/new, then
 *                             delete them from the SIM/modem
 *   qmi-sms watch [DIR]       stay connected and save each message as the
 *                             modem announces it (DIR defaults to
 *                             $XDG_DATA_HOME/sms, i.e. ~/.local/share/sms)
 *   qmi-sms send NUMBER TEXT  send (UTF-8; long texts go in several parts)
 *   qmi-sms routes            show where the modem puts incoming messages
 *   qmi-sms store             route incoming messages to modem storage
 *   qmi-sms number            the SIM's phone number (DMS 0x0024 Get MSISDN)
 *
 * WMS messages used (layout as in libqmi's qmi-service-wms.json):
 *   0x0020 Raw Send     TLV 0x01: format u8 (6 = GSM/WCDMA point to point),
 *                       length u16, PDU
 *   0x0022 Raw Read     TLV 0x01: storage u8, index u32; TLV 0x10: mode u8
 *   0x0023 Modify Tag   TLV 0x01: storage u8, index u32, tag u8
 *   0x0024 Delete       TLV 0x01: storage u8; 0x10: index u32; 0x12: mode
 *   0x0031 List         TLV 0x01: storage u8; 0x11: tag u8; 0x12: mode u8
 *   0x0032/0x0033 Set/Get Routes
 *   0x0001 Set Event Report  TLV 0x10: new MT message indicator u8 = 1;
 *          the indication (also 0x0001) has TLV 0x10 storage u8, index u32
 *          for a stored message, or 0x11 ack-needed u8 (0 = yes),
 *          transaction u32, format u8, length u16, PDU for a routed one
 *   0x0037 Send Ack     TLV 0x01: transaction u32, protocol u8 (1 = GW),
 *                       success u8
 * Storage 0 is the SIM, 1 the modem (NV). Mode 1 is GSM/WCDMA (LTE too).
 * PDUs carry the SMSC address first, as in AT+CMGR PDU mode.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/qrtr.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#include "qmi-hook.h"
#include "qmi-sms.h"

#define QMI_REQUEST  0
#define QMI_RESPONSE 2
#define QMI_INDICATION 4
#define WMS_SERVICE  5

#define WMS_EVENT      0x0001
#define WMS_SEND_ACK   0x0037
#define WMS_RAW_SEND   0x0020
#define WMS_RAW_READ   0x0022
#define WMS_MODIFY_TAG 0x0023
#define WMS_DELETE     0x0024
#define WMS_LIST       0x0031
#define WMS_SET_ROUTES 0x0032
#define WMS_GET_ROUTES 0x0033

struct qmi_hdr {
	uint8_t type;
	uint16_t txn;
	uint16_t msg;
	uint16_t len;
} __attribute__((packed));

static uint32_t wms_node, wms_port;
static uint16_t txn = 1;

/* Event Report indications can arrive while a request waits for its
 * reply. They are noted here and handled by watch afterwards. */
static int ind_stored;    /* a message was stored: fetch */
static int modem_silent;  /* a request got no answer */
static struct routed {
	uint8_t need_ack;
	uint32_t tx;
	int len;
	uint8_t pdu[400];
} routed[8];
static int nrouted;

static void note_indication(const uint8_t *buf, int n);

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

static void set_timeout(int sock, int sec)
{
	struct timeval tv = { sec, 0 };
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
		if (n < 0)
			break;
		if (from.sq_port != QRTR_PORT_CTRL || n < (int)sizeof(pkt))
			continue;
		memcpy(&pkt, buf, sizeof(pkt));
		if (ld32(&pkt.cmd) != QRTR_TYPE_NEW_SERVER)
			continue;
		if (!ld32(&pkt.server.service) && !ld32(&pkt.server.instance) &&
		    !ld32(&pkt.server.node) && !ld32(&pkt.server.port))
			break;
		if (ld32(&pkt.server.service) == want && !found) {
			*node = ld32(&pkt.server.node);
			*port = ld32(&pkt.server.port);
			found = 1;
		}
	}
	return found ? 0 : -1;
}

/* One request; returns the reply size, or -1 when the modem is silent. */
static int transact(int sock, uint16_t msg, const uint8_t *body, int body_len,
		    uint8_t *out, int out_cap)
{
	uint8_t buf[1024];
	struct qmi_hdr hdr;
	struct sockaddr_qrtr sq;
	uint16_t id = txn++;
	int i;

	if ((int)sizeof(hdr) + body_len > (int)sizeof(buf))
		return -1;
	hdr.type = QMI_REQUEST;
	hdr.txn = id;
	hdr.msg = msg;
	hdr.len = (uint16_t)body_len;
	memcpy(buf, &hdr, sizeof(hdr));
	memcpy(buf + sizeof(hdr), body, (size_t)body_len);
	memset(&sq, 0, sizeof(sq));
	sq.sq_family = AF_QIPCRTR;
	sq.sq_node = wms_node;
	sq.sq_port = wms_port;
	if (sendto(sock, buf, sizeof(hdr) + (size_t)body_len, 0, (void *)&sq,
		   sizeof(sq)) < 0)
		return -1;
	for (i = 0; i < 20; i++) {
		struct sockaddr_qrtr from;
		socklen_t fl = sizeof(from);
		struct qmi_hdr rh;
		int n = recvfrom(sock, out, out_cap, 0, (void *)&from, &fl);
		if (n < 0)
			return -1;
		if (from.sq_node != wms_node || from.sq_port != wms_port ||
		    n < (int)sizeof(rh))
			continue;
		memcpy(&rh, out, sizeof(rh));
		if (rh.type == QMI_INDICATION && rh.msg == WMS_EVENT) {
			note_indication(out, n);
			continue;
		}
		if (rh.type == QMI_RESPONSE && rh.txn == id && rh.msg == msg)
			return n;
	}
	return -1;
}

static const uint8_t *tlv_find(const uint8_t *buf, int n, uint8_t want,
			       uint16_t *len)
{
	const uint8_t *p = buf + sizeof(struct qmi_hdr), *end = buf + n;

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

/* 0 on success; otherwise prints the QMI error and returns 1 (-1: no reply). */
static int check(const char *what, const uint8_t *buf, int n)
{
	const uint8_t *v;
	uint16_t ln;

	if (n < 0) {
		fprintf(stderr, "qmi-sms: %s: no answer from the modem\n", what);
		return -1;
	}
	v = tlv_find(buf, n, 0x02, &ln);
	if (!v || ln < 4) {
		fprintf(stderr, "qmi-sms: %s: no result\n", what);
		return 1;
	}
	if (ru16(v) == 0)
		return 0;
	fprintf(stderr, "qmi-sms: %s: QMI error 0x%04x\n", what, ru16(v + 2));
	return 1;
}

static int put_u8(uint8_t *d, uint8_t type, uint8_t v)
{
	d[0] = type;
	d[1] = 1;
	d[2] = 0;
	d[3] = v;
	return 4;
}

static int put_u32(uint8_t *d, uint8_t type, uint32_t v)
{
	d[0] = type;
	d[1] = 4;
	d[2] = 0;
	d[3] = (uint8_t)v;
	d[4] = (uint8_t)(v >> 8);
	d[5] = (uint8_t)(v >> 16);
	d[6] = (uint8_t)(v >> 24);
	return 7;
}

/* ---- GSM 03.38 alphabet ------------------------------------------ */

static const uint16_t gsm7[128] = {
	'@', 0xa3, '$', 0xa5, 0xe8, 0xe9, 0xf9, 0xec, 0xf2, 0xc7, '\n', 0xd8,
	0xf8, '\r', 0xc5, 0xe5, 0x394, '_', 0x3a6, 0x393, 0x39b, 0x3a9, 0x3a0,
	0x3a8, 0x3a3, 0x398, 0x39e, 0x1b, 0xc6, 0xe6, 0xdf, 0xc9, ' ', '!', '"',
	'#', 0xa4, '%', '&', '\'', '(', ')', '*', '+', ',', '-', '.', '/', '0',
	'1', '2', '3', '4', '5', '6', '7', '8', '9', ':', ';', '<', '=', '>',
	'?', 0xa1, 'A', 'B', 'C', 'D', 'E', 'F', 'G', 'H', 'I', 'J', 'K', 'L',
	'M', 'N', 'O', 'P', 'Q', 'R', 'S', 'T', 'U', 'V', 'W', 'X', 'Y', 'Z',
	0xc4, 0xd6, 0xd1, 0xdc, 0xa7, 0xbf, 'a', 'b', 'c', 'd', 'e', 'f', 'g',
	'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u',
	'v', 'w', 'x', 'y', 'z', 0xe4, 0xf6, 0xf1, 0xfc, 0xe0,
};

/* Escape table (after 0x1b). */
static const struct { uint8_t c; uint16_t u; } gsm7x[] = {
	{ 0x0a, '\f' }, { 0x14, '^' }, { 0x28, '{' }, { 0x29, '}' },
	{ 0x2f, '\\' }, { 0x3c, '[' }, { 0x3d, '~' }, { 0x3e, ']' },
	{ 0x40, '|' }, { 0x65, 0x20ac },
};

static int put_utf8(char *o, uint32_t u)
{
	if (u < 0x80) {
		o[0] = (char)u;
		return 1;
	}
	if (u < 0x800) {
		o[0] = (char)(0xc0 | (u >> 6));
		o[1] = (char)(0x80 | (u & 0x3f));
		return 2;
	}
	if (u < 0x10000) {
		o[0] = (char)(0xe0 | (u >> 12));
		o[1] = (char)(0x80 | ((u >> 6) & 0x3f));
		o[2] = (char)(0x80 | (u & 0x3f));
		return 3;
	}
	o[0] = (char)(0xf0 | (u >> 18));
	o[1] = (char)(0x80 | ((u >> 12) & 0x3f));
	o[2] = (char)(0x80 | ((u >> 6) & 0x3f));
	o[3] = (char)(0x80 | (u & 0x3f));
	return 4;
}

/* Next code point from UTF-8; invalid bytes come out as U+FFFD. */
static uint32_t get_utf8(const char **s)
{
	const unsigned char *p = (const unsigned char *)*s;
	uint32_t u;
	int more, i;

	if (p[0] < 0x80) {
		*s += 1;
		return p[0];
	}
	if ((p[0] & 0xe0) == 0xc0) {
		u = p[0] & 0x1f;
		more = 1;
	} else if ((p[0] & 0xf0) == 0xe0) {
		u = p[0] & 0x0f;
		more = 2;
	} else if ((p[0] & 0xf8) == 0xf0) {
		u = p[0] & 0x07;
		more = 3;
	} else {
		*s += 1;
		return 0xfffd;
	}
	for (i = 1; i <= more; i++) {
		if ((p[i] & 0xc0) != 0x80) {
			*s += i;
			return 0xfffd;
		}
		u = (u << 6) | (p[i] & 0x3f);
	}
	*s += more + 1;
	return u;
}

/* Septets for one code point in GSM 7-bit: 1, 2 (escaped), or 0 if none. */
static int gsm7_code(uint32_t u, uint8_t *c)
{
	int i;

	for (i = 0; i < 128; i++)
		if (gsm7[i] == u && i != 0x1b) {
			c[0] = (uint8_t)i;
			return 1;
		}
	for (i = 0; i < (int)(sizeof(gsm7x) / sizeof(gsm7x[0])); i++)
		if (gsm7x[i].u == u) {
			c[0] = 0x1b;
			c[1] = gsm7x[i].c;
			return 2;
		}
	return 0;
}

/* Unpack n septets starting `skip` septets into packed data. */
static void unpack7(const uint8_t *d, int skip, int n, char *out, int cap)
{
	int i, o = 0, esc = 0;

	for (i = skip; i < skip + n && o < cap - 5; i++) {
		int bit = i * 7, byte = bit / 8, sh = bit % 8;
		uint8_t c = (uint8_t)((d[byte] >> sh) & 0x7f);
		uint32_t u;

		if (sh > 1)
			c = (uint8_t)((c | (d[byte + 1] << (8 - sh))) & 0x7f);
		if (esc) {
			int k;
			u = '?';
			for (k = 0; k < (int)(sizeof(gsm7x) / sizeof(gsm7x[0])); k++)
				if (gsm7x[k].c == c)
					u = gsm7x[k].u;
			esc = 0;
		} else if (c == 0x1b) {
			esc = 1;
			continue;
		} else {
			u = gsm7[c];
		}
		o += put_utf8(out + o, u);
	}
	out[o] = 0;
}

/* Swapped-nibble BCD digits (addresses, timestamps). */
static void bcd(const uint8_t *d, int digits, char *out)
{
	static const char map[] = "0123456789*#abc";
	int i;

	for (i = 0; i < digits; i++) {
		uint8_t v = i & 1 ? d[i / 2] >> 4 : d[i / 2] & 15;
		out[i] = v < 15 ? map[v] : 0;
	}
	out[digits] = 0;
}

static int bcd2(uint8_t b)
{
	return (b & 15) * 10 + (b >> 4);
}

/* ---- decoding an SMS-DELIVER ------------------------------------- */

struct sms {
	char from[64];
	char date[40];
	char text[2048];
	int ref, part, parts; /* concatenation, 0 when single */
	int is_deliver;
};

static int decode(const uint8_t *p, int n, struct sms *m)
{
	const uint8_t *end = p + n;
	int i, fo, alen, atype, dcs, udl, udhi, coding, hdr = 0;

	memset(m, 0, sizeof(*m));
	if (n < 1 || p + 1 + p[0] > end)
		return -1;
	p += 1 + p[0]; /* SMSC */
	if (p >= end)
		return -1;
	fo = *p++;
	if ((fo & 3) != 0) /* not SMS-DELIVER (status report, submit copy) */
		return 0;
	m->is_deliver = 1;
	udhi = fo & 0x40;
	if (p + 2 > end)
		return -1;
	alen = p[0];
	atype = p[1];
	p += 2;
	if (p + (alen + 1) / 2 > end)
		return -1;
	if ((atype & 0x70) == 0x50) { /* alphanumeric sender */
		unpack7(p, 0, alen * 4 / 7, m->from, sizeof(m->from));
	} else {
		char *f = m->from;
		if ((atype & 0x70) == 0x10)
			*f++ = '+';
		bcd(p, alen > 40 ? 40 : alen, f);
	}
	p += (alen + 1) / 2;
	if (p + 2 + 7 + 1 > end)
		return -1;
	dcs = p[1];
	p += 2;
	{
		int tz = bcd2(p[6] & 0xf7) * 15;
		if (p[6] & 0x08)
			tz = -tz;
		snprintf(m->date, sizeof(m->date),
			 "20%02d-%02d-%02d %02d:%02d:%02d %c%02d%02d",
			 bcd2(p[0]), bcd2(p[1]), bcd2(p[2]), bcd2(p[3]),
			 bcd2(p[4]), bcd2(p[5]), tz < 0 ? '-' : '+',
			 abs(tz) / 60, abs(tz) % 60);
	}
	p += 7;
	udl = *p++;

	coding = 0; /* 0: 7-bit, 1: 8-bit, 2: UCS-2 */
	if ((dcs & 0xc0) == 0)
		coding = (dcs >> 2) & 3;
	else if ((dcs & 0xf0) == 0xf0)
		coding = (dcs & 4) ? 1 : 0;
	else if ((dcs & 0xf0) == 0xe0)
		coding = 2;
	if (coding == 3)
		coding = 1;

	if (udhi && p < end) {
		int udhl = p[0];
		const uint8_t *h = p + 1, *he = p + 1 + udhl;
		if (he > end)
			return -1;
		while (h + 2 <= he) {
			int iei = h[0], l = h[1];
			if (iei == 0 && l == 3 && h + 5 <= he) {
				m->ref = h[2];
				m->parts = h[3];
				m->part = h[4];
			} else if (iei == 8 && l == 4 && h + 6 <= he) {
				m->ref = h[2] << 8 | h[3];
				m->parts = h[4];
				m->part = h[5];
			}
			h += 2 + l;
		}
		hdr = udhl + 1;
	}

	if (coding == 0) {
		int skip = (hdr * 8 + 6) / 7;
		if (p + (udl * 7 + 7) / 8 > end)
			udl = (int)((end - p) * 8 / 7);
		unpack7(p, skip, udl - skip, m->text, sizeof(m->text));
	} else {
		const uint8_t *t = p + hdr, *te = p + udl;
		int o = 0;
		if (te > end)
			te = end;
		if (coding == 2) {
			for (; t + 1 < te && o < (int)sizeof(m->text) - 5; t += 2) {
				uint32_t u = (uint32_t)t[0] << 8 | t[1];
				if (u >= 0xd800 && u < 0xdc00 && t + 3 < te) {
					uint32_t lo = (uint32_t)t[2] << 8 | t[3];
					u = 0x10000 + ((u - 0xd800) << 10) + (lo - 0xdc00);
					t += 2;
				}
				o += put_utf8(m->text + o, u);
			}
		} else {
			for (; t < te && o < (int)sizeof(m->text) - 3; t++)
				o += snprintf(m->text + o, 3, "%02x", *t);
		}
		m->text[o] = 0;
	}
	for (i = 0; m->text[i]; i++)
		if (m->text[i] == '\r')
			m->text[i] = '\n';
	return 1;
}

/* ---- modem storage ----------------------------------------------- */

struct entry {
	uint8_t storage, tag;
	uint32_t index;
};

/* One storage and one tag: this modem refuses a list without a tag
 * (QMI error 0x11, missing argument), so ask per tag like ModemManager. */
static int list(int sock, uint8_t storage, uint8_t tag, struct entry *e,
		int cap)
{
	uint8_t body[16], reply[2048];
	const uint8_t *v;
	uint16_t ln;
	uint32_t count, i;
	int n, k = 0;

	n = put_u8(body, 0x01, storage);
	n += put_u8(body + n, 0x11, tag);
	n += put_u8(body + n, 0x12, 1); /* GSM/WCDMA mode */
	n = transact(sock, WMS_LIST, body, n, reply, sizeof(reply));
	if (n < 0) {
		fprintf(stderr, "qmi-sms: list: no answer from the modem\n");
		modem_silent = 1;
		return -1;
	}
	/* For a tag with nothing stored this modem answers "unknown error"
	 * (0x2f, unread) or "invalid argument" (0x30, sent/unsent). */
	if (!tlv_find(reply, n, 0x01, &ln))
		return 0;
	v = tlv_find(reply, n, 0x01, &ln);
	if (!v || ln < 4)
		return 0;
	count = ru32(v);
	for (i = 0; i < count && 4 + (i + 1) * 5 <= ln && k < cap; i++) {
		e[k].storage = storage;
		e[k].index = ru32(v + 4 + i * 5);
		e[k].tag = v[4 + i * 5 + 4];
		k++;
	}
	return k;
}

static int raw_read(int sock, const struct entry *e, uint8_t *pdu, int cap)
{
	uint8_t body[32], reply[1024];
	const uint8_t *v;
	uint16_t ln, len;
	int n;

	body[0] = 0x01;
	body[1] = 5;
	body[2] = 0;
	body[3] = e->storage;
	body[4] = (uint8_t)e->index;
	body[5] = (uint8_t)(e->index >> 8);
	body[6] = (uint8_t)(e->index >> 16);
	body[7] = (uint8_t)(e->index >> 24);
	n = 8;
	n += put_u8(body + n, 0x10, 1);
	n = transact(sock, WMS_RAW_READ, body, n, reply, sizeof(reply));
	if (check("read", reply, n))
		return -1;
	v = tlv_find(reply, n, 0x01, &ln);
	if (!v || ln < 4)
		return -1;
	len = ru16(v + 2);
	if (len > ln - 4 || len > cap)
		return -1;
	memcpy(pdu, v + 4, len);
	return len;
}

static int delete_msg(int sock, const struct entry *e)
{
	uint8_t body[32], reply[256];
	int n;

	n = put_u8(body, 0x01, e->storage);
	n += put_u32(body + n, 0x10, e->index);
	n += put_u8(body + n, 0x12, 1);
	n = transact(sock, WMS_DELETE, body, n, reply, sizeof(reply));
	return check("delete", reply, n);
}

static const char *tag_name(uint8_t t)
{
	switch (t) {
	case 0: return "read";
	case 1: return "new";
	case 2: return "sent";
	case 3: return "unsent";
	default: return "?";
	}
}

static int all_entries(int sock, struct entry *e, int cap)
{
	int n = 0, k, s, t;

	for (s = 0; s < 2; s++)
		for (t = 0; t < 4; t++) {
			k = list(sock, (uint8_t)s, (uint8_t)t, e + n, cap - n);
			if (k > 0)
				n += k;
		}
	return n;
}

static int cmd_list(int sock)
{
	struct entry e[256];
	int n = all_entries(sock, e, 256), i;

	if (n == 0)
		printf("no messages\n");
	for (i = 0; i < n; i++) {
		uint8_t pdu[512];
		struct sms m;
		int len = raw_read(sock, &e[i], pdu, sizeof(pdu));

		printf("%s #%u %s", e[i].storage ? "modem" : "sim", e[i].index,
		       tag_name(e[i].tag));
		if (len < 0 || decode(pdu, len, &m) < 0) {
			printf("  (unreadable)\n");
			continue;
		}
		if (!m.is_deliver) {
			printf("  (not a received message)\n");
			continue;
		}
		printf("  %s  %s", m.from, m.date);
		if (m.parts)
			printf("  part %d/%d ref %d", m.part, m.parts, m.ref);
		printf("\n  %s\n", m.text);
	}
	return 0;
}

/* The network resends an MT message it got no RP-ACK for. The service
 * centre timestamp stays, so the same sender, time, part and text is
 * the same message, not a second one. Store-and-notify is supposed to
 * make the modem ACK; a copy still shows up about a minute later. */
static void seen_key(const struct sms *m, char *out, int cap)
{
	int n, i;

	n = snprintf(out, (size_t)cap, "%s\t%s\t%d/%d\t%d\t",
		     m->from, m->date, m->part, m->parts, m->ref);
	if (n < 0 || n >= cap)
		return;
	for (i = 0; m->text[i] && n < cap - 1; i++) {
		char c = m->text[i];
		if (c == '\n' || c == '\r' || c == '\t')
			c = ' ';
		out[n++] = c;
	}
	out[n] = 0;
}

static int seen_before(const char *dir, const struct sms *m)
{
	char path[512], key[2300], line[2300];
	FILE *f;

	seen_key(m, key, (int)sizeof(key));
	snprintf(path, sizeof(path), "%s/.seen", dir);
	f = fopen(path, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		size_t n = strlen(line);
		if (n && line[n - 1] == '\n')
			line[--n] = 0;
		if (!strcmp(line, key)) {
			fclose(f);
			return 1;
		}
	}
	fclose(f);
	return 0;
}

static void seen_add(const char *dir, const struct sms *m)
{
	char path[512], key[2300];
	FILE *f;

	seen_key(m, key, (int)sizeof(key));
	snprintf(path, sizeof(path), "%s/.seen", dir);
	mkdir(dir, 0700);
	f = fopen(path, "a");
	if (!f)
		return;
	fprintf(f, "%s\n", key);
	fclose(f);
}

/* Write one message to DIR/new/NAME through a temporary file, so a
 * reader never sees half a message. Returns 0 when saved. */
static int save_one(const char *dir, const char *name, const struct sms *m)
{
	char path[512], tmp[512];
	FILE *f;

	snprintf(path, sizeof(path), "%s/new", dir);
	mkdir(dir, 0700);
	mkdir(path, 0700);
	snprintf(tmp, sizeof(tmp), "%s/.tmp-%d", dir, (int)getpid());
	snprintf(path, sizeof(path), "%s/new/%s", dir, name);
	f = fopen(tmp, "w");
	if (!f) {
		perror(tmp);
		return -1;
	}
	fprintf(f, "From: %s\nDate: %s\n", m->from, m->date);
	if (m->parts)
		fprintf(f, "Part: %d/%d ref %d\n", m->part, m->parts, m->ref);
	fprintf(f, "\n%s\n", m->text);
	if (fclose(f) || rename(tmp, path)) {
		perror(path);
		return -1;
	}
	printf("%s from %s\n", path, m->from);
	fflush(stdout);
	return 0;
}

static int sms_new; /* a message was saved; the sms hook should run */

/* 0 saved or already saved, -1 could not write it. */
static int keep(const char *dir, const char *name, const struct sms *m)
{
	if (seen_before(dir, m)) {
		printf("duplicate from %s at %s\n", m->from, m->date);
		fflush(stdout);
		return 0;
	}
	if (save_one(dir, name, m))
		return -1;
	seen_add(dir, m);
	sms_new = 1;
	return 0;
}

/* The sms hook can run for minutes (it answers the text). Start it and
 * return; the watcher has to stay on the socket to save the next part. */
static void fire_sms(const char *dir)
{
	int hc;

	if (!sms_new)
		return;
	sms_new = 0;
	qmi_reap();
	hc = qmi_hook("wms", dir, 0);
	if (hc != -1 && hc != 0)
		return;
	if (qmi_hook("sms", dir, 1) == 0)
		printf("hook sms\n");
	fflush(stdout);
}

/* Save each received message as DIR/new/<time>-<storage>-<index>, then
 * delete it from the modem. Parts of long messages are saved as they
 * come; the "Part:" header says which one it is. */
static int cmd_fetch(int sock, const char *dir)
{
	struct entry e[256];
	char name[64];
	int n = all_entries(sock, e, 256), i;

	for (i = 0; i < n; i++) {
		uint8_t pdu[512];
		struct sms m;
		int len, rc;

		if (e[i].tag > 1) /* our own sent/unsent copies */
			continue;
		len = raw_read(sock, &e[i], pdu, sizeof(pdu));
		if (len < 0)
			continue;
		rc = decode(pdu, len, &m);
		if (rc == 1) {
			snprintf(name, sizeof(name), "%ld-%u-%u", (long)time(NULL),
				 e[i].storage, e[i].index);
			if (keep(dir, name, &m))
				return 1;
		}
		/* Only delete what was saved, or what is not a message at all. */
		if (rc == 1 || rc == 0)
			delete_msg(sock, &e[i]);
	}
	return 0;
}

/* ---- watching ---------------------------------------------------- */

static void note_indication(const uint8_t *buf, int n)
{
	const uint8_t *v;
	uint16_t ln;

	if (tlv_find(buf, n, 0x10, &ln))
		ind_stored = 1;
	v = tlv_find(buf, n, 0x11, &ln);
	if (v && ln >= 8 && nrouted < 8) {
		struct routed *r = &routed[nrouted];
		int len = ru16(v + 6);
		if (len <= ln - 8 && len <= (int)sizeof(r->pdu)) {
			r->need_ack = v[0] == 0;
			r->tx = ru32(v + 1);
			r->len = len;
			memcpy(r->pdu, v + 8, (size_t)len);
			nrouted++;
		}
	}
}

static void send_ack(int sock, uint32_t tx)
{
	uint8_t body[16], reply[256];
	int n;

	body[0] = 0x01;
	body[1] = 6;
	body[2] = 0;
	body[3] = (uint8_t)tx;
	body[4] = (uint8_t)(tx >> 8);
	body[5] = (uint8_t)(tx >> 16);
	body[6] = (uint8_t)(tx >> 24);
	body[7] = 1; /* GSM/WCDMA */
	body[8] = 1; /* success */
	n = transact(sock, WMS_SEND_ACK, body, 9, reply, sizeof(reply));
	check("ack", reply, n);
}

/* Messages the modem handed over in the indication itself (routes set to
 * "transfer"): save, then acknowledge so the network does not resend. */
static void handle_routed(int sock, const char *dir)
{
	static unsigned seq;
	while (nrouted > 0) {
		struct routed r = routed[--nrouted];
		struct sms m;
		char name[64];

		if (decode(r.pdu, r.len, &m) == 1) {
			snprintf(name, sizeof(name), "%ld-t%u", (long)time(NULL), seq++);
			keep(dir, name, &m);
		}
		if (r.need_ack)
			send_ack(sock, r.tx);
	}
}

static int sms_sock = -1;
static char sms_dir_keep[512];

static int sms_arm(int sock, const char *dir)
{
	uint8_t body[8], buf[256];
	int n;

	snprintf(sms_dir_keep, sizeof(sms_dir_keep), "%s", dir);
	sms_sock = sock;
	n = put_u8(body, 0x10, 1);
	n = transact(sock, WMS_EVENT, body, n, buf, sizeof(buf));
	if (check("set event report", buf, n))
		return 1;
	if (cmd_fetch(sock, dir) || modem_silent)
		return 1;
	fire_sms(dir);
	return 0;
}

int sms_setup(const char *dir)
{
	int sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);

	if (sock < 0)
		return 1;
	if (lookup(sock, WMS_SERVICE, &wms_node, &wms_port)) {
		close(sock);
		return 1;
	}
	set_timeout(sock, 5);
	return sms_arm(sock, dir);
}

/* Wait up to timeout_ms for one indication and handle it. -1 waits
 * until the modem sends something. Returns 1 when the modem is gone. */
int sms_poll(int timeout_ms)
{
	struct pollfd pfd;
	struct sockaddr_qrtr from;
	socklen_t fl = sizeof(from);
	struct qmi_hdr rh;
	uint8_t buf[2048];
	int n;

	qmi_reap();
	if (sms_sock < 0) {
		if (timeout_ms > 0)
			poll(NULL, 0, timeout_ms);
		return 0;
	}
	if (!ind_stored && !nrouted) {
		pfd.fd = sms_sock;
		pfd.events = POLLIN;
		n = poll(&pfd, 1, timeout_ms);
		if (n == 0 || (n < 0 && errno == EINTR))
			return 0;
		if (n < 0)
			return 1;
		set_timeout(sms_sock, 5);
		n = (int)recvfrom(sms_sock, buf, sizeof(buf), 0, (void *)&from, &fl);
		if (n < 0)
			return errno == EAGAIN || errno == EWOULDBLOCK ? 0 : 1;
		if (from.sq_port == QRTR_PORT_CTRL) {
			struct qrtr_ctrl_pkt pkt;
			if (n >= (int)sizeof(pkt)) {
				memcpy(&pkt, buf, sizeof(pkt));
				if ((ld32(&pkt.cmd) == QRTR_TYPE_DEL_SERVER &&
				     ld32(&pkt.server.port) == wms_port) ||
				    (ld32(&pkt.cmd) == QRTR_TYPE_BYE &&
				     ld32(&pkt.client.node) == wms_node)) {
					fprintf(stderr, "qmi-sms: WMS went away\n");
					close(sms_sock);
					sms_sock = -1;
					return timeout_ms < 0 ? 1 : 0;
				}
			}
		} else if (from.sq_node == wms_node && from.sq_port == wms_port &&
			   n >= (int)sizeof(rh)) {
			memcpy(&rh, buf, sizeof(rh));
			if (rh.type == QMI_INDICATION && rh.msg == WMS_EVENT)
				note_indication(buf, n);
		}
	}
	handle_routed(sms_sock, sms_dir_keep);
	if (ind_stored) {
		ind_stored = 0;
		modem_silent = 0;
		if (cmd_fetch(sms_sock, sms_dir_keep) || modem_silent) {
			fprintf(stderr, "qmi-sms: modem stopped answering\n");
			close(sms_sock);
			sms_sock = -1;
			return timeout_ms < 0 ? 1 : 0;
		}
	}
	fire_sms(sms_dir_keep);
	return 0;
}

static int cmd_watch(int sock, const char *dir)
{
	if (sms_arm(sock, dir))
		return 1;
	printf("watching, saving to %s/new\n", dir);
	fflush(stdout);
	for (;;)
		if (sms_poll(-1))
			return 1;
}

/* ---- sending ----------------------------------------------------- */

static int raw_send(int sock, const uint8_t *pdu, int len)
{
	uint8_t body[400], reply[256];
	const uint8_t *v;
	uint16_t ln;
	int n;

	body[0] = 0x01;
	body[1] = (uint8_t)(len + 3);
	body[2] = 0;
	body[3] = 6; /* GSM/WCDMA point to point */
	body[4] = (uint8_t)len;
	body[5] = (uint8_t)(len >> 8);
	memcpy(body + 6, pdu, (size_t)len);
	n = 6 + len;
	set_timeout(sock, 60); /* the network can take a while */
	n = transact(sock, WMS_RAW_SEND, body, n, reply, sizeof(reply));
	set_timeout(sock, 5);
	if (n > 0) {
		v = tlv_find(reply, n, 0x12, &ln);
		if (v && ln >= 3 && check("send", reply, n))
			fprintf(stderr, "qmi-sms: network RP cause %u, TP cause %u\n",
				ru16(v), v[2]);
	}
	return check("send", reply, n);
}

/* Build one SMS-SUBMIT. ud holds septets (7-bit, unpacked) or UCS-2
 * bytes; udh (may be NULL) is the user data header with its length byte. */
static int submit_pdu(uint8_t *pdu, const char *number, int ucs2,
		      const uint8_t *udh, const uint8_t *ud, int udlen)
{
	int n = 0, digits = 0, i, hl = udh ? udh[0] + 1 : 0;
	const char *d = number;

	pdu[n++] = 0x00; /* SMSC from the SIM */
	pdu[n++] = (uint8_t)(0x01 | (udh ? 0x40 : 0)); /* SUBMIT, UDHI */
	pdu[n++] = 0x00; /* message reference: the modem fills it in */
	if (*d == '+')
		d++;
	for (i = 0; d[i]; i++)
		if (d[i] >= '0' && d[i] <= '9')
			digits++;
	pdu[n++] = (uint8_t)digits;
	pdu[n++] = number[0] == '+' ? 0x91 : 0x81;
	for (i = 0; *d; d++) {
		if (*d < '0' || *d > '9')
			continue;
		if (i & 1)
			pdu[n + i / 2] = (uint8_t)((pdu[n + i / 2] & 0x0f) |
						   ((*d - '0') << 4));
		else
			pdu[n + i / 2] = (uint8_t)(0xf0 | (*d - '0'));
		i++;
	}
	n += (digits + 1) / 2;
	pdu[n++] = 0x00; /* PID */
	pdu[n++] = ucs2 ? 0x08 : 0x00; /* DCS */
	if (ucs2) {
		pdu[n++] = (uint8_t)(hl + udlen);
		if (udh)
			memcpy(pdu + n, udh, (size_t)hl);
		n += hl;
		memcpy(pdu + n, ud, (size_t)udlen);
		n += udlen;
	} else {
		/* UDL counts septets; the header is padded to a septet edge. */
		int skip = (hl * 8 + 6) / 7, total = skip + udlen, bits;
		uint8_t *o = pdu + n + 1;

		pdu[n] = (uint8_t)total;
		memset(o, 0, (size_t)((total * 7 + 7) / 8));
		if (udh)
			memcpy(o, udh, (size_t)hl);
		for (i = 0; i < udlen; i++) {
			bits = (skip + i) * 7;
			o[bits / 8] |= (uint8_t)(ud[i] << (bits % 8));
			if (bits % 8 > 1)
				o[bits / 8 + 1] |= (uint8_t)(ud[i] >> (8 - bits % 8));
		}
		n += 1 + (total * 7 + 7) / 8;
	}
	return n;
}

static int cmd_send(int sock, const char *number, const char *text)
{
	static uint8_t ud[2048];
	const char *s;
	int ucs2 = 0, len = 0, per, parts, i;
	uint8_t ref = (uint8_t)(time(NULL) ^ getpid());

	for (s = text; *s;) { /* 7-bit if every character has a GSM code */
		uint8_t c[2];
		if (!gsm7_code(get_utf8(&s), c)) {
			ucs2 = 1;
			break;
		}
	}
	for (s = text; *s && len < (int)sizeof(ud) - 4;) {
		uint32_t u = get_utf8(&s);
		if (ucs2) {
			if (u > 0xffff) { /* surrogate pair */
				uint32_t v = u - 0x10000;
				uint16_t hi = (uint16_t)(0xd800 + (v >> 10));
				uint16_t lo = (uint16_t)(0xdc00 + (v & 0x3ff));
				ud[len++] = (uint8_t)(hi >> 8);
				ud[len++] = (uint8_t)hi;
				ud[len++] = (uint8_t)(lo >> 8);
				ud[len++] = (uint8_t)lo;
			} else {
				ud[len++] = (uint8_t)(u >> 8);
				ud[len++] = (uint8_t)u;
			}
		} else {
			len += gsm7_code(u, ud + len);
		}
	}
	if (len <= (ucs2 ? 140 : 160)) {
		uint8_t pdu[200];
		int n = submit_pdu(pdu, number, ucs2, NULL, ud, len);
		if (raw_send(sock, pdu, n))
			return 1;
		printf("sent\n");
		return 0;
	}
	/* Concatenated: the 6-byte header leaves 134 bytes or 153 septets.
	 * Cut points first (never inside an escape or a surrogate pair),
	 * since every part carries the total. */
	per = ucs2 ? 134 : 153;
	{
		static int cut[256];
		int off = 0;

		parts = 0;
		while (off < len) {
			int chunk = len - off < per ? len - off : per;
			if (chunk == per && !ucs2 && ud[off + chunk - 1] == 0x1b)
				chunk--;
			if (chunk == per && ucs2 &&
			    (ud[off + chunk - 2] & 0xfc) == 0xd8)
				chunk -= 2;
			if (parts == 255) {
				fprintf(stderr, "qmi-sms: text too long\n");
				return 1;
			}
			cut[parts++] = off;
			off += chunk;
		}
		cut[parts] = len;
		for (i = 0; i < parts; i++) {
			uint8_t udh[6] = { 5, 0, 3, ref, (uint8_t)parts,
					   (uint8_t)(i + 1) };
			uint8_t pdu[200];
			int n = submit_pdu(pdu, number, ucs2, udh, ud + cut[i],
					   cut[i + 1] - cut[i]);
			if (raw_send(sock, pdu, n))
				return 1;
		}
	}
	printf("sent in %d parts\n", parts);
	return 0;
}

/* ---- routes ------------------------------------------------------ */

static int cmd_routes(int sock)
{
	static const char *st[] = { "sim", "modem" };
	static const char *act[] = { "discard", "store+notify", "transfer",
				     "transfer+ack" };
	uint8_t reply[512];
	const uint8_t *v;
	uint16_t ln, cnt, i;
	int n = transact(sock, WMS_GET_ROUTES, NULL, 0, reply, sizeof(reply));

	if (check("get routes", reply, n))
		return 1;
	v = tlv_find(reply, n, 0x01, &ln);
	if (!v || ln < 2)
		return 1;
	cnt = ru16(v);
	for (i = 0; i < cnt && 2 + (i + 1) * 4 <= ln; i++) {
		const uint8_t *r = v + 2 + i * 4;
		printf("type %u class %u -> %s, %s\n", r[0], r[1],
		       r[2] < 2 ? st[r[2]] : "none", r[3] < 4 ? act[r[3]] : "?");
	}
	return 0;
}

/* Every class the modem reports (0-3, 4 "none", 5): store on the modem
 * and notify. The default "transfer" hands a message to a listening
 * client and keeps nothing, so with no client it was lost. */
static int cmd_store(int sock)
{
	uint8_t body[64], reply[256];
	int n = 0, c;

	body[n++] = 0x01;
	body[n++] = 2 + 6 * 4;
	body[n++] = 0;
	body[n++] = 6;
	body[n++] = 0;
	for (c = 0; c <= 5; c++) {
		body[n++] = 0;           /* point to point */
		body[n++] = (uint8_t)c;  /* message class */
		body[n++] = 1;           /* modem (NV) */
		body[n++] = 1;           /* store and notify */
	}
	n = transact(sock, WMS_SET_ROUTES, body, n, reply, sizeof(reply));
	if (check("set routes", reply, n))
		return 1;
	return cmd_routes(sock);
}

/* DMS (service 2) Get MSISDN: TLV 0x01 is the voice number. */
static int cmd_number(int sock)
{
	uint8_t reply[512];
	const uint8_t *v;
	uint16_t ln;
	uint32_t node = wms_node, port = wms_port;
	int n;

	if (lookup(sock, 2, &wms_node, &wms_port)) {
		fprintf(stderr, "qmi-sms: no DMS service\n");
		return 1;
	}
	set_timeout(sock, 5);
	n = transact(sock, 0x0024, NULL, 0, reply, sizeof(reply));
	wms_node = node;
	wms_port = port;
	if (check("get number", reply, n))
		return 1;
	v = tlv_find(reply, n, 0x01, &ln);
	if (!v || !ln) {
		printf("the SIM has no number stored\n");
		return 1;
	}
	printf("%.*s\n", (int)ln, (const char *)v);
	return 0;
}

static int selftest(void)
{
	static const char dir[] = "/tmp/sms-seen-test";
	struct sms m;
	char path[512];
	const char *names[] = { "a", "b", "c", "d" };
	int i;

	for (i = 0; i < 4; i++) {
		snprintf(path, sizeof(path), "%s/new/%s", dir, names[i]);
		unlink(path);
	}
	snprintf(path, sizeof(path), "%s/.seen", dir);
	unlink(path);
	snprintf(path, sizeof(path), "%s/new", dir);
	rmdir(path);
	rmdir(dir);
	if (mkdir(dir, 0700)) {
		perror(dir);
		return 1;
	}
	memset(&m, 0, sizeof(m));
	snprintf(m.from, sizeof(m.from), "+5511999");
	snprintf(m.date, sizeof(m.date), "2026-12-22 12:09:28 -0300");
	snprintf(m.text, sizeof(m.text), "Hi\nthere");
	if (keep(dir, "a", &m))
		return 1;
	snprintf(path, sizeof(path), "%s/new/a", dir);
	if (access(path, F_OK))
		return 1;
	if (keep(dir, "b", &m))
		return 1;
	snprintf(path, sizeof(path), "%s/new/b", dir);
	if (!access(path, F_OK))
		return 1;
	snprintf(m.text, sizeof(m.text), "other");
	if (keep(dir, "c", &m))
		return 1;
	snprintf(path, sizeof(path), "%s/new/c", dir);
	if (access(path, F_OK))
		return 1;
	snprintf(m.text, sizeof(m.text), "Hi\nthere");
	m.part = 2;
	m.parts = 3;
	m.ref = 9;
	if (keep(dir, "d", &m))
		return 1;
	snprintf(path, sizeof(path), "%s/new/d", dir);
	if (access(path, F_OK))
		return 1;
	printf("seen ok\n");
	return 0;
}

#ifndef MODEM_EMBED
int main(int argc, char **argv)
{
	int sock, rc;

	if (argc >= 2 && !strcmp(argv[1], "selftest"))
		return selftest();
	if (argc < 2) {
		fprintf(stderr, "usage: qmi-sms list | fetch DIR | watch [DIR]"
				" | send NUMBER TEXT | routes | store | number\n");
		return 2;
	}
	sock = socket(AF_QIPCRTR, SOCK_DGRAM, 0);
	if (sock < 0) {
		perror("qmi-sms: socket");
		return 1;
	}
	if (lookup(sock, WMS_SERVICE, &wms_node, &wms_port)) {
		fprintf(stderr, "qmi-sms: no WMS service (is the modem up?)\n");
		return 1;
	}
	set_timeout(sock, 5);
	if (!strcmp(argv[1], "list"))
		rc = cmd_list(sock);
	else if (!strcmp(argv[1], "fetch") && argc == 3)
		rc = cmd_fetch(sock, argv[2]);
	else if (!strcmp(argv[1], "watch") && argc <= 3) {
		char dir[512];
		const char *x = getenv("XDG_DATA_HOME"), *h = getenv("HOME");
		if (argc == 3)
			snprintf(dir, sizeof(dir), "%s", argv[2]);
		else if (x && *x)
			snprintf(dir, sizeof(dir), "%s/sms", x);
		else
			snprintf(dir, sizeof(dir), "%s/.local/share/sms", h ? h : ".");
		rc = cmd_watch(sock, dir);
	}
	else if (!strcmp(argv[1], "send") && argc == 4)
		rc = cmd_send(sock, argv[2], argv[3]);
	else if (!strcmp(argv[1], "routes"))
		rc = cmd_routes(sock);
	else if (!strcmp(argv[1], "store"))
		rc = cmd_store(sock);
	else if (!strcmp(argv[1], "number"))
		rc = cmd_number(sock);
	else {
		fprintf(stderr, "qmi-sms: unknown command\n");
		rc = 2;
	}
	close(sock);
	return rc;
}
#endif
