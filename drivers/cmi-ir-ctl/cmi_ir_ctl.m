/*
 * cmi-ir-ctl -- Xiaomi Mi 10 Pro (cmi) iOS 27.3 IR Blaster CLI + App Registrar
 */

#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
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

static int
ir_send(uint32_t freq_hz, uint32_t duty_pct, const uint32_t *pulses, size_t count)
{
	int fd = open(CMI_IR_DEV, O_WRONLY);
	if (fd < 0) {
		fprintf(stderr, "open(%s) failed: %s (%d)\n", CMI_IR_DEV, strerror(errno), errno);
		return 1;
	}
	ioctl(fd, CMI_IR_IOC_SET_CARRIER, &freq_hz);
	ioctl(fd, CMI_IR_IOC_SET_DUTY, &duty_pct);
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
	uint32_t frame = (uint32_t)addr | ((uint32_t)(uint8_t)(~addr) << 8) |
	                 ((uint32_t)cmd << 16) | ((uint32_t)(uint8_t)(~cmd) << 24);
	out[n++] = 9000; out[n++] = 4500;
	for (int i = 0; i < 32; i++) {
		out[n++] = 560;
		out[n++] = (frame & (1u << i)) ? 1690 : 560;
	}
	out[n++] = 560; out[n++] = 40000;
	return n;
}

/* TCL 112-bit AC protocol (TCL112AC, 38kHz, 14 bytes LSB-first) */
static size_t
encode_tcl(int power, const char *mode_s, int temp, const char *fan_s, uint32_t *out)
{
	uint8_t mode = 0x03;
	if (strcmp(mode_s, "auto") == 0) mode = 0x08;
	else if (strcmp(mode_s, "cool") == 0) mode = 0x03;
	else if (strcmp(mode_s, "dry") == 0) mode = 0x02;
	else if (strcmp(mode_s, "fan") == 0) mode = 0x07;
	else if (strcmp(mode_s, "heat") == 0) mode = 0x01;
	uint8_t fan = 0x00;
	if (strcmp(fan_s, "low") == 0) fan = 0x02;
	else if (strcmp(fan_s, "mid") == 0) fan = 0x03;
	else if (strcmp(fan_s, "high") == 0) fan = 0x05;
	if (temp < 16) temp = 16;
	if (temp > 31) temp = 31;

	uint8_t f1[14] = {0x23, 0xCB, 0x26, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x25};
	uint8_t f2[14] = {0};
	f2[0] = 0x23; f2[1] = 0xCB; f2[2] = 0x26; f2[3] = 0x01; f2[4] = 0x00;
	f2[5] = (uint8_t)(0x20 | (power ? 0x04 : 0x00));
	f2[6] = mode;
	f2[7] = (mode == 0x03 || mode == 0x01) ? (uint8_t)(31 - temp) : 0x08;
	f2[8] = (uint8_t)(((mode == 0x02) ? 0x00 : fan) | 0x38);
	f2[12] = 0x80;
	uint8_t sum = 0;
	for (int k = 0; k < 13; k++) sum = (uint8_t)(sum + f2[k]);
	f2[13] = sum;

	size_t n = 0;
	out[n++] = 3100; out[n++] = 1600;
	for (int k = 0; k < 14; k++)
		for (int bit = 0; bit < 8; bit++) { out[n++] = 480; out[n++] = (f1[k] & (1u << bit)) ? 1100 : 350; }
	out[n++] = 480; out[n++] = 70000;
	out[n++] = 3100; out[n++] = 1600;
	for (int k = 0; k < 14; k++)
		for (int bit = 0; bit < 8; bit++) { out[n++] = 480; out[n++] = (f2[k] & (1u << bit)) ? 1100 : 350; }
	out[n++] = 480; out[n++] = 30000;
	return n;
}

static size_t
encode_gree(int power, const char *mode_s, int temp, const char *fan_s, uint32_t *out)
{
	uint8_t mode = 1;
	if (strcmp(mode_s, "auto") == 0) mode = 0;
	else if (strcmp(mode_s, "cool") == 0) mode = 1;
	else if (strcmp(mode_s, "dry") == 0) mode = 2;
	else if (strcmp(mode_s, "fan") == 0) mode = 3;
	else if (strcmp(mode_s, "heat") == 0) mode = 4;
	uint8_t fan = 0;
	if (strcmp(fan_s, "low") == 0) fan = 1;
	else if (strcmp(fan_s, "mid") == 0) fan = 2;
	else if (strcmp(fan_s, "high") == 0) fan = 3;
	if (temp < 16) temp = 16;
	if (temp > 30) temp = 30;
	uint8_t b[8] = {0};
	b[0] = (uint8_t)((mode & 0x7u) | ((power ? 1u : 0u) << 3) | ((fan & 0x3u) << 4));
	b[1] = (uint8_t)((temp - 16) & 0x0fu);
	b[2] = 0x20; b[3] = 0x50; b[5] = 0x20;
	uint8_t csum = (uint8_t)((((b[0] & 0x0fu) + (b[1] & 0x0fu) + (b[2] & 0x0fu) + (b[3] & 0x0fu) +
	                           ((b[4] >> 4) & 0x0fu) + ((b[5] >> 4) & 0x0fu) + ((b[6] >> 4) & 0x0fu) + 10u) & 0x0fu));
	b[7] = (uint8_t)(csum << 4);
	size_t n = 0;
	out[n++] = 9000; out[n++] = 4500;
	for (int i = 0; i < 4; i++)
		for (int bit = 0; bit < 8; bit++) { out[n++] = 620; out[n++] = (b[i] & (1u << bit)) ? 1660 : 540; }
	const int sep[3] = {0, 1, 0};
	for (int i = 0; i < 3; i++) { out[n++] = 620; out[n++] = sep[i] ? 1660 : 540; }
	out[n++] = 620; out[n++] = 19980;
	for (int i = 4; i < 8; i++)
		for (int bit = 0; bit < 8; bit++) { out[n++] = 620; out[n++] = (b[i] & (1u << bit)) ? 1660 : 540; }
	out[n++] = 620; out[n++] = 40000;
	return n;
}

static size_t
encode_midea(int power, const char *mode_s, int temp, const char *fan_s, uint32_t *out)
{
	static const uint8_t temp_map[14] = {0x0,0x1,0x3,0x2,0x6,0x7,0x5,0x4,0xc,0xd,0x9,0x8,0xa,0xb};
	uint8_t b0 = 0xb2, b1 = 0xbf, b2 = 0x00;
	if (!power) { b1 = 0x7b; b2 = 0xe0; }
	else {
		uint8_t fan = 0xb;
		if (strcmp(fan_s, "low") == 0) fan = 0x9;
		else if (strcmp(fan_s, "mid") == 0) fan = 0x5;
		else if (strcmp(fan_s, "high") == 0) fan = 0x3;
		b1 = (uint8_t)((fan << 4) | 0x0fu);
		uint8_t mode = 0x0;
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
		out[n++] = 4400; out[n++] = 4400;
		for (int i = 0; i < 6; i++)
			for (int bit = 7; bit >= 0; bit--) { out[n++] = 540; out[n++] = (bytes[i] & (1u << bit)) ? 1620 : 540; }
		out[n++] = 540; out[n++] = (rep == 0) ? 5220 : 30000;
	}
	return n;
}

static int
cmd_register_app(const char *app_path)
{
	@autoreleasepool {
		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
		Class wsCls = NSClassFromString(@"LSApplicationWorkspace");
		if (!wsCls) {
			fprintf(stderr, "LSApplicationWorkspace not found\n");
			return 1;
		}
		id ws = ((id (*)(id, SEL))objc_msgSend)(wsCls, sel_registerName("defaultWorkspace"));
		NSString *path = [NSString stringWithUTF8String:app_path];
		NSURL *url = [NSURL fileURLWithPath:path];
		NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[path stringByAppendingPathComponent:@"Info.plist"]];
		NSString *bid = info[@"CFBundleIdentifier"] ?: @"com.cmi.ir-remote";

		NSDictionary *dict = @{
			@"ApplicationType": @"System",
			@"CFBundleIdentifier": bid,
			@"CodeInfoIdentifier": bid,
			@"CompatibilityState": @0,
			@"IsDeletable": @NO,
			@"Path": path,
			@"SequenceNumber": @0,
			@"SignerOrganization": @"Apple Inc.",
		};

		BOOL ok1 = NO, ok2 = NO, ok3 = NO;
		SEL s1 = sel_registerName("registerApplicationDictionary:");
		if ([ws respondsToSelector:s1]) {
			ok1 = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, s1, dict);
		}
		SEL s2 = sel_registerName("registerApplication:");
		if (!ok1 && [ws respondsToSelector:s2]) {
			ok2 = ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, s2, url);
		}
		/* Skip _LSPrivateRebuildApplicationDatabasesForSystemApps which deadlocks lsd/SpringBoard for ~3min */
		ok3 = NO;
		SEL s4 = sel_registerName("applicationIsInstalled:");
		BOOL inst = [ws respondsToSelector:s4] ? ((BOOL (*)(id, SEL, id))objc_msgSend)(ws, s4, bid) : NO;
		printf("register %s (%s): dict=%d url=%d rebuild=%d installed=%d\n", app_path, bid.UTF8String, ok1, ok2, ok3, inst);
		return (ok1 || ok2 || ok3 || inst) ? 0 : 1;
	}
}

int
main(int argc, char **argv)
{
	if (argc < 2) {
		printf("Usage: cmi-ir-ctl <info|burst|nec|tcl|gree|midea|raw|register>\n");
		return 1;
	}
	uint32_t pulses[2048];
	if (strcmp(argv[1], "info") == 0) {
		char buf[256] = {0}; size_t len = sizeof(buf) - 1;
		if (sysctlbyname("hw.cmi_ir_info", buf, &len, NULL, 0) < 0) { perror("sysctl"); return 1; }
		printf("%s\n", buf);
		return 0;
	}
	if (strcmp(argv[1], "register") == 0 && argc >= 3) {
		return cmd_register_app(argv[2]);
	}
	if (strcmp(argv[1], "burst") == 0) {
		int cnt = (argc >= 3) ? atoi(argv[2]) : 5;
		size_t n = encode_nec(0x00, 0x45, pulses);
		for (int i = 0; i < cnt; i++) if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("burst OK (%d NEC frames)\n", cnt);
		return 0;
	}
	if (strcmp(argv[1], "tcl-fd") == 0 && argc >= 5) {
		uint32_t freq = (uint32_t)strtoul(argv[2], NULL, 10);
		uint32_t duty = (uint32_t)strtoul(argv[3], NULL, 10);
		int temp = atoi(argv[4]);
		size_t n = encode_tcl(1, "cool", temp, "auto", pulses);
		if (ir_send(freq, duty, pulses, n) != 0) return 1;
		printf("TCL-FD freq=%u duty=%u temp=%d OK\n", freq, duty, temp);
		return 0;
	}
	if (strcmp(argv[1], "rail") == 0 && argc >= 3) {
		int v = atoi(argv[2]);
		if (sysctlbyname("hw.cmi_ir_rail", NULL, NULL, &v, sizeof(v)) < 0) { perror("hw.cmi_ir_rail"); return 1; }
		printf("rail %d enabled OK\n", v);
		return 0;
	}
	if (strcmp(argv[1], "sweep") == 0) {
		const uint32_t freqs[] = {36000, 37000, 38000, 39000, 40000};
		const uint32_t duties[] = {33, 50, 70};
		size_t n = encode_tcl(1, "cool", 25, "auto", pulses);
		for (size_t di = 0; di < 3; di++) {
			for (size_t fi = 0; fi < 5; fi++) {
				printf("TX freq=%u duty=%u ...\n", freqs[fi], duties[di]);
				fflush(stdout);
				ir_send(freqs[fi], duties[di], pulses, n);
				usleep(700000);
			}
		}
		return 0;
	}
	if (strcmp(argv[1], "tcl") == 0 && argc >= 6) {
		int pwr = atoi(argv[2]), temp = atoi(argv[4]);
		size_t n = encode_tcl(pwr, argv[3], temp, argv[5], pulses);
		if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("TCL pwr=%d mode=%s temp=%d fan=%s (%zu pulses) OK\n", pwr, argv[3], temp, argv[5], n);
		return 0;
	}
	if (strcmp(argv[1], "gree") == 0 && argc >= 6) {
		int pwr = atoi(argv[2]), temp = atoi(argv[4]);
		size_t n = encode_gree(pwr, argv[3], temp, argv[5], pulses);
		if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("GREE pwr=%d mode=%s temp=%d fan=%s (%zu pulses) OK\n", pwr, argv[3], temp, argv[5], n);
		return 0;
	}
	if (strcmp(argv[1], "midea") == 0 && argc >= 6) {
		int pwr = atoi(argv[2]), temp = atoi(argv[4]);
		size_t n = encode_midea(pwr, argv[3], temp, argv[5], pulses);
		if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("MIDEA pwr=%d mode=%s temp=%d fan=%s (%zu pulses) OK\n", pwr, argv[3], temp, argv[5], n);
		return 0;
	}
	if (strcmp(argv[1], "nec") == 0 && argc >= 4) {
		uint8_t a = (uint8_t)strtoul(argv[2], NULL, 16), c = (uint8_t)strtoul(argv[3], NULL, 16);
		int rep = (argc >= 5) ? atoi(argv[4]) : 1;
		size_t n = encode_nec(a, c, pulses);
		for (int i = 0; i < rep; i++) if (ir_send(38000, 33, pulses, n) != 0) return 1;
		printf("NEC addr=0x%02x cmd=0x%02x rep=%d OK\n", a, c, rep);
		return 0;
	}
	if (strcmp(argv[1], "raw") == 0 && argc >= 5) {
		uint32_t freq = (uint32_t)strtoul(argv[2], NULL, 10), duty = (uint32_t)strtoul(argv[3], NULL, 10);
		size_t n = 0;
		for (int i = 4; i < argc && n < 2048; i++) pulses[n++] = (uint32_t)strtoul(argv[i], NULL, 10);
		if (ir_send(freq, duty, pulses, n) != 0) return 1;
		printf("RAW freq=%u duty=%u pulses=%zu OK\n", freq, duty, n);
		return 0;
	}
	return 1;
}
