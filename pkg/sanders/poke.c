/* Write one 32-bit word through /dev/mem: poke ADDR VALUE. Debug only. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	unsigned long addr, base, off;
	volatile uint32_t *p;
	uint32_t val;
	void *map;
	int fd;

	if (argc != 3) {
		fprintf(stderr, "usage: poke ADDR VALUE\n");
		return 1;
	}
	addr = strtoul(argv[1], 0, 0);
	val = strtoul(argv[2], 0, 0);
	base = addr & ~0xfffUL;
	off = addr - base;
	fd = open("/dev/mem", O_RDWR | O_SYNC);
	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	map = mmap(0, 0x1000, PROT_READ | PROT_WRITE, MAP_SHARED, fd, base);
	if (map == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	p = (volatile uint32_t *)((char *)map + off);
	*p = val;
	printf("%08lx: %08x\n", addr, *p);
	return 0;
}
