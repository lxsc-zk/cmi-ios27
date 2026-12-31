#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

struct sweet_pmem_rw { uint64_t pa; uint64_t val; uint32_t width; uint32_t pad; };
#define SWEET_PMEM_RD _IOWR('P', 1, struct sweet_pmem_rw)
#define SWEET_PMEM_WR _IOW('P', 2, struct sweet_pmem_rw)

static int pm_fd = -1;
static uint32_t rd32(uint64_t pa) { struct sweet_pmem_rw r = { pa, 0, 4, 0 }; ioctl(pm_fd, SWEET_PMEM_RD, &r); return (uint32_t)r.val; }
static void wr32(uint64_t pa, uint32_t v) { struct sweet_pmem_rw r = { pa, v, 4, 0 }; ioctl(pm_fd, SWEET_PMEM_WR, &r); }

#define EAST 0x03500000ULL
#define SDA 85
#define SCL 86
static void pin_hi(unsigned g) { wr32(EAST + g * 0x1000ULL, 0x003); }
static void pin_lo(unsigned g) { wr32(EAST + g * 0x1000ULL + 4, 0); wr32(EAST + g * 0x1000ULL, 0x200); }
static int pin_rd(unsigned g) { return (rd32(EAST + g * 0x1000ULL + 4) & 1) ? 1 : 0; }
static void dly(void) { usleep(5); }
static void start(void) { pin_hi(SDA); pin_hi(SCL); dly(); pin_lo(SDA); dly(); pin_lo(SCL); dly(); }
static void stop(void)  { pin_lo(SDA); dly(); pin_hi(SCL); dly(); pin_hi(SDA); dly(); }
static int tx(uint8_t b) {
	for (int i = 7; i >= 0; i--) { if ((b >> i) & 1) pin_hi(SDA); else pin_lo(SDA); dly(); pin_hi(SCL); dly(); pin_lo(SCL); }
	pin_hi(SDA); dly(); pin_hi(SCL); dly(); int ack = (pin_rd(SDA) == 0); pin_lo(SCL); dly(); return ack ? 0 : -1;
}
static uint8_t rx(int ack) {
	uint8_t b = 0; pin_hi(SDA);
	for (int i = 7; i >= 0; i--) { dly(); pin_hi(SCL); dly(); if (pin_rd(SDA)) b |= (1u << i); pin_lo(SCL); }
	if (ack) pin_lo(SDA); else pin_hi(SDA); dly(); pin_hi(SCL); dly(); pin_lo(SCL); pin_hi(SDA); return b;
}
static int wr8(uint8_t a, uint8_t r, uint8_t v) { start(); int rc = tx((a<<1)|0); if (!rc) rc = tx(r); if (!rc) rc = tx(v); stop(); return rc; }
static int rd8(uint8_t a, uint8_t r, uint8_t *v) {
	start(); int rc = tx((a<<1)|0); if (!rc) rc = tx(r);
	if (!rc) { start(); rc = tx((a<<1)|1); if (!rc) *v = rx(0); }
	stop(); return rc;
}
static uint8_t tas_rd(uint8_t a, uint8_t b, uint8_t p, uint8_t r) {
	uint8_t v = 0xff; wr8(a, 0, 0); wr8(a, 0x7f, b); wr8(a, 0, p); rd8(a, r, &v); return v;
}

int main(void) {
	pm_fd = open("/dev/pmem", O_RDWR);
	pin_hi(SDA); pin_hi(SCL);
	uint8_t regs[] = { 0x04, 0x05, 0x07, 0x22, 0x35, 0x36, 0x68, 0x69, 0x6a, 0x7d };
	for (int i = 0; i < (int)sizeof(regs); i++)
		printf("B0P0[0x%02x]=0x%02x ", regs[i], tas_rd(0x4c, 0, 0, regs[i]));
	printf("\n");
	/* Also check if QUAT_MI2S BCLK (GPIO 58) & WS (GPIO 59) are toggling! */
	int bclk_hi = 0, ws_hi = 0, d0_hi = 0, d1_hi = 0;
	for (int i = 0; i < 200; i++) {
		if (rd32(0x03900000ULL + 58*0x1000ULL + 4) & 1) bclk_hi++;
		if (rd32(0x03900000ULL + 59*0x1000ULL + 4) & 1) ws_hi++;
		if (rd32(0x03900000ULL + 60*0x1000ULL + 4) & 1) d0_hi++;
		if (rd32(0x03900000ULL + 61*0x1000ULL + 4) & 1) d1_hi++;
	}
	printf("MI2S pins (200 samples): BCLK58=%d WS59=%d SD0_60=%d SD1_61=%d\n", bclk_hi, ws_hi, d0_hi, d1_hi);
	return 0;
}
