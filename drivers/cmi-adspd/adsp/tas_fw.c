#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int pm_fd = -1;
static uint32_t rd32(uint64_t pa) { uint32_t v = 0; pread(pm_fd, &v, 4, (off_t)pa); return v; }
static void wr32(uint64_t pa, uint32_t v) { pwrite(pm_fd, &v, 4, (off_t)pa); }

#define EAST 0x03500000ULL
#define SDA 85
#define SCL 86
static void pin_hi(unsigned g) { wr32(EAST + g * 0x1000ULL, 0x003); }
static void pin_lo(unsigned g) { wr32(EAST + g * 0x1000ULL + 4, 0); wr32(EAST + g * 0x1000ULL, 0x200); }
static int pin_rd(unsigned g) { return (rd32(EAST + g * 0x1000ULL + 4) & 1) ? 1 : 0; }
static void dly(void) { usleep(2); }
static void start(void) { pin_hi(SDA); pin_hi(SCL); dly(); pin_lo(SDA); dly(); pin_lo(SCL); dly(); }
static void stop(void)  { pin_lo(SDA); dly(); pin_hi(SCL); dly(); pin_hi(SDA); dly(); }
static int tx(uint8_t b) {
	for (int i = 7; i >= 0; i--) { if ((b >> i) & 1) pin_hi(SDA); else pin_lo(SDA); dly(); pin_hi(SCL); dly(); pin_lo(SCL); }
	pin_hi(SDA); dly(); pin_hi(SCL); dly(); int ack = (pin_rd(SDA) == 0); pin_lo(SCL); dly(); return ack ? 0 : -1;
}
static int wr8(uint8_t a, uint8_t r, uint8_t v) { start(); int rc = tx((a << 1) | 0); if (!rc) rc = tx(r); if (!rc) rc = tx(v); stop(); return rc; }
static int tas_wr(uint8_t a, uint8_t book, uint8_t page, uint8_t reg, uint8_t val) {
	if (wr8(a, 0x00, 0x00)) return -1;
	if (wr8(a, 0x7f, book)) return -1;
	if (wr8(a, 0x00, page)) return -1;
	return wr8(a, reg, val);
}
static int tas_burst(uint8_t a, uint8_t book, uint8_t page, uint8_t reg, const uint8_t *d, int n) {
	if (wr8(a, 0x00, 0x00)) return -1;
	if (wr8(a, 0x7f, book)) return -1;
	if (wr8(a, 0x00, page)) return -1;
	start();
	int rc = tx((a << 1) | 0);
	if (!rc) rc = tx(reg);
	for (int i = 0; i < n && !rc; i++) rc = tx(d[i]);
	stop();
	return rc;
}

static int load_block(uint8_t addr, const uint8_t *buf, unsigned ncmd) {
	int err = 0;
	unsigned i = 0;
	while (i < ncmd) {
		const uint8_t *p = buf + i * 4;
		uint8_t b = p[0], pg = p[1], off = p[2], val = p[3];
		i++;
		if (off <= 0x7f) {
			if (tas_wr(addr, b, pg, off, val)) err++;
		} else if (off == 0x81) {
			usleep(((unsigned)b << 8 | pg) * 1000u);
		} else if (off == 0x85) {
			unsigned len = ((unsigned)b << 8) | pg;
			const uint8_t *q = buf + i * 4;
			if (len > 1) {
				if (tas_burst(addr, q[0], q[1], q[2], q + 3, (int)len)) err++;
			} else if (len == 1) {
				if (tas_wr(addr, q[0], q[1], q[2], q[3])) err++;
			}
			unsigned extra = (len + 3 + 3) / 4;
			i += extra;
		}
	}
	return err;
}

int main(void) {
	pm_fd = open("/dev/pmem", O_RDWR);
	FILE *f = fopen("/private/var/local/tas2559_uCDSP.bin", "rb");
	if (!f) { perror("tas2559_uCDSP.bin"); return 1; }
	fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
	uint8_t *fw = malloc((size_t)sz);
	fread(fw, 1, (size_t)sz, f); fclose(f);

	pin_hi(SDA); pin_hi(SCL); usleep(100);
	/* SW reset DevA & DevB */
	tas_wr(0x4c, 0, 0, 0x01, 0x01);
	tas_wr(0x4d, 0, 0, 0x01, 0x01);
	usleep(5000);

	int e1 = load_block(0x4c, fw + 17383, 623); /* Prog[2] RAM Mode DevA */
	int e2 = load_block(0x4d, fw + 19887, 8);   /* Prog[2] RAM Mode DevB */
	int e3 = load_block(0x4c, fw + 629, 15);    /* PLL[2] 48kHz 1.536MHz */

	/* Xiaomi tas2559_DevStartup + tas2559_DevMute(false) */
	tas_wr(0x4c, 0, 1, 0x3d, 0x01); /* GPIO1 = BCLK */
	tas_wr(0x4c, 0, 1, 0x3e, 0x01); /* GPIO2 = WCLK */
	tas_wr(0x4c, 0, 0, 0x05, 0xa0);
	tas_wr(0x4c, 0, 0, 0x05, 0xa3);
	tas_wr(0x4c, 0, 0, 0x04, 0xf8);
	usleep(5000);
	tas_wr(0x4d, 0, 0, 0x04, 0x02); /* TAS2560_DEV_MODE_REG */
	tas_wr(0x4d, 0, 0, 0x07, 0x40); /* TAS2560 unmute */
	tas_wr(0x4c, 0, 0, 0x07, 0x00); /* TAS2559 unmute */
	tas_wr(0x4c, 100, 0, 0x07, 0x00); /* TAS2559 soft unmute */

	printf("tas_fw RAM Mode loaded: e1=%d e2=%d e3=%d\n", e1, e2, e3);
	fflush(stdout);
	return 0;
}
