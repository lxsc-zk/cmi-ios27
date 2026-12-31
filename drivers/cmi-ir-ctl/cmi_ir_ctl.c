/*
 * cmi-ir-ctl -- Xiaomi Mi 10 Pro (cmi) iOS 27.3 IR Blaster CLI
 * Talks to /dev/cmi_ir (QUPv3_0 SE2 GENI SPI IR driver).
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CMI_IR_DEV              "/dev/cmi_ir"
#define CMI_IR_IOC_SET_CARRIER  _IOW(0x49, 1, uint32_t)
#define CMI_IR_IOC_SET_DUTY     _IOW(0x49, 2, uint32_t)
#define CMI_IR_IOC_GET_CARRIER  _IOR(0x49, 3, uint32_t)
#define CMI_IR_IOC_GET_DUTY     _IOR(0x49, 4, uint32_t)

static int
ir_send(uint32_t freq_hz, uint32_t duty_pct, const uint32_t *pulses, size_t count)
{
	int fd = open(CMI_IR_DEV, O_WRONLY);
	if (fd < 0) {
		fprintf(stderr, "open(%s) failed: %s (%d)\n", CMI_IR_DEV, strerror(errno), errno);
		return 1;
	}
	if (ioctl(fd, CMI_IR_IOC_SET_CARRIER, &freq_hz) < 0) {
		fprintf(stderr, "SET_CARRIER(%u) failed: %s\n", freq_hz, strerror(errno));
		close(fd);
		return 1;
	}
	if (ioctl(fd, CMI_IR_IOC_SET_DUTY, &duty_pct) < 0) {
		fprintf(stderr, "SET_DUTY(%u) failed: %s\n", duty_pct, strerror(errno));
		close(fd);
		return 1;
	}
	ssize_t nbytes = (ssize_t)(count * sizeof(uint32_t));
	ssize_t wr = write(fd, pulses, (size_t)nbytes);
	int saved = errno;
	close(fd);
	if (wr != nbytes) {
		fprintf(stderr, "write(%zd) failed: wr=%zd err=%s (%d)\n", nbytes, wr, strerror(saved), saved);
		return 1;
	}
	return 0;
}

static size_t
encode_nec(uint8_t addr, uint8_t cmd, uint32_t *out)
{
	size_t n = 0;
	uint32_t frame = (uint32_t)addr |
	                 ((uint32_t)(uint8_t)(~addr) << 8) |
	                 ((uint32_t)cmd << 16) |
	                 ((uint32_t)(uint8_t)(~cmd) << 24);
	out[n++] = 9000;
	out[n++] = 4500;
	for (int i = 0; i < 32; i++) {
		out[n++] = 560;
		out[n++] = (frame & (1u << i)) ? 1690 : 560;
	}
	out[n++] = 560;
	out[n++] = 40000;
	return n;
}

static size_t
encode_nec_ext(uint16_t addr, uint16_t cmd, uint32_t *out)
{
	size_t n = 0;
	uint32_t frame = (uint32_t)addr | ((uint32_t)cmd << 16);
	out[n++] = 9000;
	out[n++] = 4500;
	for (int i = 0; i < 32; i++) {
		out[n++] = 560;
		out[n++] = (frame & (1u << i)) ? 1690 : 560;
	}
	out[n++] = 560;
	out[n++] = 40000;
	return n;
}

static size_t
encode_sony(int bits, uint32_t addr, uint32_t cmd, uint32_t *out)
{
	size_t n = 0;
	uint32_t frame = (cmd & 0x7fu) | (addr << 7);
	out[n++] = 2400;
	out[n++] = 600;
	for (int i = 0; i < bits; i++) {
		out[n++] = (frame & (1u << i)) ? 1200 : 600;
		out[n++] = 600;
	}
	out[n - 1] = 25000;
	return n;
}

/* Gree AC (YB1F2 / YAN1F1) 67-bit protocol (35 bits + 20ms gap + 32 bits) */
static size_t
encode_gree(int power, const char *mode_s, int temp, const char *fan_s, uint32_t *out)
{
	uint8_t mode = 1; /* 0=auto, 1=cool, 2=dry, 3=fan, 4=heat */
	if (strcmp(mode_s, "auto") == 0) mode = 0;
	else if (strcmp(mode_s, "cool") == 0) mode = 1;
	else if (strcmp(mode_s, "dry") == 0) mode = 2;
	else if (strcmp(mode_s, "fan") == 0) mode = 3;
	else if (strcmp(mode_s, "heat") == 0) mode = 4;

	uint8_t fan = 0; /* 0=auto, 1=low, 2=mid, 3=high */
	if (strcmp(fan_s, "low") == 0) fan = 1;
	else if (strcmp(fan_s, "mid") == 0) fan = 2;
	else if (strcmp(fan_s, "high") == 0) fan = 3;

	if (temp < 16) temp = 16;
	if (temp > 30) temp = 30;
	uint8_t t = (uint8_t)(temp - 16);

	uint8_t b[8] = {0};
	b[0] = (uint8_t)((mode & 0x7u) | ((power ? 1u : 0u) << 3) | ((fan & 0x3u) << 4));
	b[1] = (uint8_t)(t & 0x0fu);
	b[2] = 0x20; /* light on */
	b[3] = 0x50; /* Gree fixed nibble */
	b[4] = 0x00;
	b[5] = 0x20;
	b[6] = 0x00;
	/* Checksum in upper nibble of b[7]: ((mode - 1) + temp_nibble + 5 + ... ) & 0xf */
	uint8_t csum = (uint8_t)((((b[0] & 0x0fu) + (b[1] & 0x0fu) + (b[2] & 0x0fu) + (b[3] & 0x0fu) +
	                           ((b[4] >> 4) & 0x0fu) + ((b[5] >> 4) & 0x0fu) + ((b[6] >> 4) & 0x0fu) + 10u) & 0x0fu));
	b[7] = (uint8_t)(csum << 4);

	size_t n = 0;
	out[n++] = 9000;
	out[n++] = 4500;
	/* First 32 bits (b[0..3]) LSB first */
	for (int i = 0; i < 4; i++) {
		for (int bit = 0; bit < 8; bit++) {
			out[n++] = 620;
			out[n++] = (b[i] & (1u << bit)) ? 1660 : 540;
		}
	}
	/* 3-bit separator 010 */
	const int sep[3] = {0, 1, 0};
	for (int i = 0; i < 3; i++) {
		out[n++] = 620;
		out[n++] = sep[i] ? 1660 : 540;
	}
	out[n++] = 620;
	out[n++] = 19980;
	/* Second 32 bits (b[4..7]) LSB first */
	for (int i = 4; i < 8; i++) {
		for (int bit = 0; bit < 8; bit++) {
			out[n++] = 620;
			out[n++] = (b[i] & (1u << bit)) ? 1660 : 540;
		}
	}
	out[n++] = 620;
	out[n++] = 40000;
	return n;
}

/* Midea / Coolix 48-bit AC protocol (B2 BF ... + repeated frame) */
static size_t
encode_midea(int power, const char *mode_s, int temp, const char *fan_s, uint32_t *out)
{
	static const uint8_t temp_map[14] = {
		0x0, 0x1, 0x3, 0x2, 0x6, 0x7, 0x5, 0x4, 0xc, 0xd, 0x9, 0x8, 0xa, 0xb
	}; /* 17..30C */
	uint8_t b0 = 0xb2;
	uint8_t b1 = 0xbf;
	uint8_t b2 = 0x00;

	if (!power) {
		b1 = 0x7b;
		b2 = 0xe0;
	} else {
		uint8_t fan = 0xb; /* auto */
		if (strcmp(fan_s, "low") == 0) fan = 0x9;
		else if (strcmp(fan_s, "mid") == 0) fan = 0x5;
		else if (strcmp(fan_s, "high") == 0) fan = 0x3;
		b1 = (uint8_t)((fan << 4) | 0x0fu);

		uint8_t mode = 0x0; /* cool */
		if (strcmp(mode_s, "dry") == 0) mode = 0x4;
		else if (strcmp(mode_s, "auto") == 0) mode = 0x8;
		else if (strcmp(mode_s, "heat") == 0) mode = 0xc;
		else if (strcmp(mode_s, "fan") == 0) { mode = 0x4; temp = 31; }

		uint8_t tn = (temp >= 17 && temp <= 30) ? temp_map[temp - 17] : 0xe;
		b2 = (uint8_t)((tn << 4) | mode);
	}

	uint8_t bytes[6] = { b0, (uint8_t)~b0, b1, (uint8_t)~b1, b2, (uint8_t)~b2 };
	size_t n = 0;
	for (int rep = 0; rep < 2; rep++) {
		out[n++] = 4400;
		out[n++] = 4400;
		for (int i = 0; i < 6; i++) {
			for (int bit = 7; bit >= 0; bit--) {
				out[n++] = 540;
				out[n++] = (bytes[i] & (1u << bit)) ? 1620 : 540;
			}
		}
		out[n++] = 540;
		out[n++] = (rep == 0) ? 5220 : 30000;
	}
	return n;
}

static int
cmd_info(void)
{
	char buf[256] = {0};
	size_t len = sizeof(buf) - 1;
	if (sysctlbyname("hw.cmi_ir_info", buf, &len, NULL, 0) < 0) {
		perror("sysctlbyname(hw.cmi_ir_info)");
		return 1;
	}
	printf("%s\n", buf);
	return 0;
}

static void
usage(void)
{
	printf("Usage:\n"
	       "  cmi-ir-ctl info\n"
	       "  cmi-ir-ctl burst [count]\n"
	       "  cmi-ir-ctl nec <addr_hex> <cmd_hex> [repeats]\n"
	       "  cmi-ir-ctl nec-ext <addr16_hex> <cmd16_hex> [repeats]\n"
	       "  cmi-ir-ctl sony <12|15|20> <addr_hex> <cmd_hex> [repeats]\n"
	       "  cmi-ir-ctl gree <0|1> <auto|cool|dry|fan|heat> <16-30> <auto|low|mid|high>\n"
	       "  cmi-ir-ctl midea <0|1> <cool|dry|auto|heat|fan> <17-30> <auto|low|mid|high>\n"
	       "  cmi-ir-ctl raw <freq_hz> <duty_pct> <us0> <us1> ...\n");
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}
	uint32_t pulses[2048];

	if (strcmp(argv[1], "info") == 0) {
		return cmd_info();
	}
	if (strcmp(argv[1], "burst") == 0) {
		int cnt = (argc >= 3) ? atoi(argv[2]) : 5;
		if (cnt < 1) cnt = 1;
		if (cnt > 50) cnt = 50;
		size_t n = encode_nec(0x00, 0x45, pulses);
		for (int i = 0; i < cnt; i++) {
			if (ir_send(38000, 33, pulses, n) != 0) return 1;
		}
		printf("burst OK (%d NEC frames @ 38kHz)\n", cnt);
		return 0;
	}
	if (strcmp(argv[1], "nec") == 0 && argc >= 4) {
		uint8_t addr = (uint8_t)strtoul(argv[2], NULL, 16);
		uint8_t cmd  = (uint8_t)strtoul(argv[3], NULL, 16);
		int rep = (argc >= 5) ? atoi(argv[4]) : 1;
		size_t n = encode_nec(addr, cmd, pulses);
		for (int i = 0; i < rep; i++) {
			if (ir_send(38000, 33, pulses, n) != 0) return 1;
		}
		printf("NEC addr=0x%02x cmd=0x%02x rep=%d OK\n", addr, cmd, rep);
		return 0;
	}
	if (strcmp(argv[1], "nec-ext") == 0 && argc >= 4) {
		uint16_t addr = (uint16_t)strtoul(argv[2], NULL, 16);
		uint16_t cmd  = (uint16_t)strtoul(argv[3], NULL, 16);
		int rep = (argc >= 5) ? atoi(argv[4]) : 1;
		size_t n = encode_nec_ext(addr, cmd, pulses);
		for (int i = 0; i < rep; i++) {
			if (ir_send(38000, 33, pulses, n) != 0) return 1;
		}
		printf("NEC-EXT addr=0x%04x cmd=0x%04x rep=%d OK\n", addr, cmd, rep);
		return 0;
	}
	if (strcmp(argv[1], "sony") == 0 && argc >= 5) {
		int bits = atoi(argv[2]);
		uint32_t addr = (uint32_t)strtoul(argv[3], NULL, 16);
		uint32_t cmd  = (uint32_t)strtoul(argv[4], NULL, 16);
		int rep = (argc >= 6) ? atoi(argv[5]) : 3;
		size_t n = encode_sony(bits, addr, cmd, pulses);
		for (int i = 0; i < rep; i++) {
			if (ir_send(40000, 33, pulses, n) != 0) return 1;
		}
		printf("SONY-%d addr=0x%x cmd=0x%x rep=%d OK\n", bits, addr, cmd, rep);
		return 0;
	}
	if (strcmp(argv[1], "gree") == 0 && argc >= 6) {
		int pwr = atoi(argv[2]);
		int temp = atoi(argv[4]);
		size_t n = encode_gree(pwr, argv[3], temp, argv[5], pulses);
		if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("GREE pwr=%d mode=%s temp=%d fan=%s (%zu pulses) OK\n", pwr, argv[3], temp, argv[5], n);
		return 0;
	}
	if (strcmp(argv[1], "midea") == 0 && argc >= 6) {
		int pwr = atoi(argv[2]);
		int temp = atoi(argv[4]);
		size_t n = encode_midea(pwr, argv[3], temp, argv[5], pulses);
		if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("MIDEA pwr=%d mode=%s temp=%d fan=%s (%zu pulses) OK\n", pwr, argv[3], temp, argv[5], n);
		return 0;
	}
	if (strcmp(argv[1], "raw") == 0 && argc >= 5) {
		uint32_t freq = (uint32_t)strtoul(argv[2], NULL, 10);
		uint32_t duty = (uint32_t)strtoul(argv[3], NULL, 10);
		size_t n = 0;
		for (int i = 4; i < argc && n < 2048; i++)
			pulses[n++] = (uint32_t)strtoul(argv[i], NULL, 10);
		if (ir_send(freq, duty, pulses, n) != 0) return 1;
		printf("RAW freq=%u duty=%u pulses=%zu OK\n", freq, duty, n);
		return 0;
	}

	usage();
	return 1;
}
