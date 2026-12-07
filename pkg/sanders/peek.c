/* Read-only /dev/mem dump: peek ADDR [COUNT] prints COUNT 32-bit words. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	unsigned long addr, base, off, n, i;
	volatile uint32_t *p;
	void *map;
	int fd;

	if (argc < 2) {
		fprintf(stderr, "usage: peek ADDR [COUNT]\n");
		return 1;
	}
	addr = strtoul(argv[1], 0, 0);
	n = argc > 2 ? strtoul(argv[2], 0, 0) : 1;
	base = addr & ~0xfffUL;
	off = addr - base;
	fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	map = mmap(0, off + n * 4 + 0x1000, PROT_READ, MAP_SHARED, fd, base);
	if (map == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	p = (volatile uint32_t *)((char *)map + off);
	for (i = 0; i < n; i++) {
		if (i % 4 == 0)
			printf("%s%08lx:", i ? "\n" : "", addr + i * 4);
		printf(" %08x", p[i]);
	}
	printf("\n");
	return 0;
}
