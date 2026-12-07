/* Send one QMAP (mux 1) frame holding an IPv6/UDP packet on rmnet_ipa0.
 * Test tool for the IPA uplink path; needs no data session.
 * usage: qmap-send [ifname [byte0 [byte1 [src-ipv6]]]]   (QMAP header bytes, hex)
 */
#include <stdlib.h>
#include <arpa/inet.h>
#include <linux/if_packet.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define ETH_P_MAP 0x00f9

int main(int argc, char **argv)
{
	const char *ifname = argc > 1 ? argv[1] : "rmnet_ipa0";
	uint8_t f[4 + 40 + 8 + 8];
	struct sockaddr_ll sll;
	uint16_t plen = 8 + 8;		/* UDP header + payload */
	uint16_t qlen = 40 + plen;
	int fd;
	ssize_t n;

	memset(f, 0, sizeof(f));
	f[0] = argc > 2 ? strtoul(argv[2], 0, 16) : 0;	/* pad/flags */
	f[1] = argc > 3 ? strtoul(argv[3], 0, 16) : 1;	/* mux id */
	f[2] = qlen >> 8;
	f[3] = qlen & 0xff;
	f[4] = 0x60;			/* IPv6 */
	f[8] = plen >> 8;
	f[9] = plen & 0xff;
	f[10] = 17;			/* UDP */
	f[11] = 64;
	/* src fe80::1, dst 2001:db8::1 (documentation prefix) */
	f[12] = 0xfe; f[13] = 0x80; f[27] = 1;
	f[28] = 0x20; f[29] = 0x01; f[30] = 0x0d; f[31] = 0xb8; f[43] = 1;
	f[44] = 0x30; f[45] = 0x39;	/* sport 12345 */
	f[46] = 0x00; f[47] = 0x09;	/* dport 9 (discard) */
	f[48] = plen >> 8; f[49] = plen & 0xff;
	memcpy(f + 52, "IPATEST!", 8);
	if (argc > 4 && inet_pton(AF_INET6, argv[4], f + 12) != 1) {
		fprintf(stderr, "bad source address %s\n", argv[4]);
		return 1;
	}

	fd = socket(AF_PACKET, SOCK_DGRAM, htons(ETH_P_MAP));
	if (fd < 0) {
		perror("socket");
		return 1;
	}
	memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = htons(ETH_P_MAP);
	sll.sll_ifindex = if_nametoindex(ifname);
	if (!sll.sll_ifindex) {
		perror(ifname);
		return 1;
	}
	n = sendto(fd, f, sizeof(f), 0, (struct sockaddr *)&sll, sizeof(sll));
	if (n < 0) {
		perror("sendto");
		return 1;
	}
	printf("sent %zd bytes on %s hdr %02x %02x\n", n, ifname, f[0], f[1]);
	return 0;
}
