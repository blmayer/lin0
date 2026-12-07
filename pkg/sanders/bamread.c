#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

/* IPA BAM at 0x7904000, v1.7 register map. Read only. */
int main(void)
{
	int fd, pipe;
	volatile uint32_t *b;
	void *map;

	fd = open("/dev/mem", O_RDONLY | O_SYNC);
	if (fd < 0) {
		perror("open /dev/mem");
		return 1;
	}
	map = mmap(0, 0x40000, PROT_READ, MAP_SHARED, fd, 0x7900000);
	if (map == MAP_FAILED) {
		perror("mmap");
		return 1;
	}
	b = (volatile uint32_t *)((char *)map + 0x4000);
	printf("ctrl %08x rev %08x pipes %08x cnfg %08x\n",
	       b[0x00000 / 4], b[0x01000 / 4], b[0x01008 / 4], b[0x0007c / 4]);
	for (pipe = 2; pipe <= 5; pipe++) {
		uint32_t base = 0x1000 * pipe;
		printf("pipe %d ctrl %08x irqen %08x st %08x fifo %08x sz %08x evnt %08x sw %08x\n",
		       pipe,
		       b[(0x13000 + base) / 4],
		       b[(0x13018 + base) / 4],
		       b[(0x13010 + base) / 4],
		       b[(0x1381c + base) / 4],
		       b[(0x13820 + base) / 4],
		       b[(0x13818 + base) / 4],
		       b[(0x13800 + base) / 4]);
	}
	return 0;
}
