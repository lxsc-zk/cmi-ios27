#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int pm_fd = -1;
static uint32_t rd32(uint64_t pa) { uint32_t v = 0; pread(pm_fd, &v, 4, (off_t)pa); return v; }
static void wr32(uint64_t pa, uint32_t v) { pwrite(pm_fd, &v, 4, (off_t)pa); }

#define EAST  0x03500000ULL
#define NORTH 0x03900000ULL
#define SOUTH 0x03d00000ULL
#define SDA 85
#define SCL 86

static void gpio_out(uint64_t tile, unsigned g, int val) { wr32(tile + g * 0x1000ULL + 4, val ? 2 : 0); wr32(tile + g * 0x1000ULL, 0x200); }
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
static int wr8(uint8_t a, uint8_t r, uint8_t v) { start(); int rc = tx((a << 1) | 0); if (!rc) rc = tx(r); if (!rc) rc = tx(v); stop(); return rc; }
static int tas_wr(uint8_t a, uint8_t book, uint8_t page, uint8_t reg, uint8_t val) {
	if (wr8(a, 0x00, 0x00)) return -1;
	if (wr8(a, 0x7f, book)) return -1;
	if (wr8(a, 0x00, page)) return -1;
	return wr8(a, reg, val);
}

int main(void) {
	pm_fd = open("/dev/pmem", O_RDWR);
	if (pm_fd < 0) { perror("/dev/pmem"); return 1; }

	/* 1. Mux QUAT_MI2S pins GPIO 57..61 (NORTH, func 1 = qua_mi2s, 8mA) */
	for (unsigned g = 57; g <= 61; g++) wr32(NORTH + g * 0x1000ULL, 0x0c4);

	/* 2. Release TAS2559 (GPIO 14) & TAS2560 (GPIO 25) from reset */
	gpio_out(SOUTH, 14, 0); gpio_out(SOUTH, 25, 0); usleep(2000);
	gpio_out(SOUTH, 14, 1); gpio_out(SOUTH, 25, 1); usleep(10000);
	pin_hi(SDA); pin_hi(SCL); usleep(100);

	int err = 0;
	if (tas_wr(0x4c, 0x00, 0x00, 0x01, 0x01) != 0) err++; /* SW reset */
	usleep(5000);

	/* 3. Factory MIX 2S 48kHz BCLK 1.536MHz PLL table from tas2559_uCDSP.bin */
	static const uint8_t pll[][4] = {
		{0x00, 0x01, 0x73, 0x0f},
		{0x00, 0x01, 0x74, 0x00},
		{0x64, 0x00, 0x1b, 0x01},
		{0x64, 0x00, 0x1c, 0x30},
		{0x64, 0x00, 0x1d, 0x00},
		{0x64, 0x00, 0x1e, 0x00},
		{0x64, 0x00, 0x20, 0x03},
		{0x64, 0x00, 0x22, 0x08},
		{0x64, 0x00, 0x02, 0x10},
		{0x64, 0x00, 0x21, 0x08},
		{0x64, 0x00, 0x01, 0x08},
		{0x64, 0x00, 0x2b, 0x00},
		{0x64, 0x00, 0x2c, 0x40},
		{0x64, 0x00, 0x1f, 0x20},
		{0x64, 0x00, 0x2a, 0x00},
	};
	for (int i = 0; i < 15; i++) {
		if (tas_wr(0x4c, pll[i][0], pll[i][1], pll[i][2], pll[i][3]) != 0) err++;
	}

	/* 4. ROM Mode 1 + power up + unmute */
	if (tas_wr(0x4c, 0x00, 0x00, 0x22, 0x01) != 0) err++;
	if (tas_wr(0x4c, 0x00, 0x00, 0x05, 0xa3) != 0) err++;
	if (tas_wr(0x4c, 0x00, 0x00, 0x04, 0xb8) != 0) err++;
	if (tas_wr(0x4c, 0x00, 0x00, 0x07, 0x00) != 0) err++;

	printf("tas2559 REAL pread/pwrite init done: err=%d\n", err); fflush(stdout); return 0;
}
