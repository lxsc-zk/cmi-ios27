#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
static uint32_t rd32(int fd, uint64_t pa) { uint32_t v = 0; pread(fd, &v, 4, (off_t)pa); return v; }
int main(void) {
	int fd = open("/dev/pmem", O_RDWR);
	int c57=0, c58=0, c59=0, c60=0, c61=0;
	for (int i = 0; i < 400; i++) {
		if (rd32(fd, 0x03900000ULL + 57*0x1000ULL + 4) & 1) c57++;
		if (rd32(fd, 0x03900000ULL + 58*0x1000ULL + 4) & 1) c58++;
		if (rd32(fd, 0x03900000ULL + 59*0x1000ULL + 4) & 1) c59++;
		if (rd32(fd, 0x03900000ULL + 60*0x1000ULL + 4) & 1) c60++;
		if (rd32(fd, 0x03900000ULL + 61*0x1000ULL + 4) & 1) c61++;
	}
	printf("LIVE MI2S(400): MCLK57=%d BCLK58=%d WS59=%d SD0_60=%d SD1_61=%d\n", c57, c58, c59, c60, c61);
	return 0;
}
