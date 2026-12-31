/*
 * netsvc.m — Publish/unpublish an interface (e.g. pdp_ip0) to iOS 26 configd
 *            SCDynamicStore so IPMonitor manages default route & mDNSResponder
 *            gets DNS servers. Sets PrimaryRank="Last" for pdp_ip* so Wi-Fi
 *            (en0) always takes priority when connected and 4G LTE seamlessly
 *            takes over when Wi-Fi disconnects.
 */
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>

typedef const struct __SCDynamicStore *SCDynamicStoreRef;
extern SCDynamicStoreRef SCDynamicStoreCreate(CFAllocatorRef, CFStringRef, void *, void *);
extern CFPropertyListRef SCDynamicStoreCopyValue(SCDynamicStoreRef, CFStringRef);
extern Boolean SCDynamicStoreSetMultiple(SCDynamicStoreRef, CFDictionaryRef, CFArrayRef, CFArrayRef);
extern Boolean SCDynamicStoreRemoveValue(SCDynamicStoreRef, CFStringRef);
extern int SCError(void);
extern const char *SCErrorString(int);

static NSString *service_id(NSString *ifname)
{
	if ([ifname isEqualToString:@"ue0"])
		return @"5EE7C0DE-0000-4000-8000-000000000001";
	uint32_t h = 2166136261u;
	for (const char *c = ifname.UTF8String; *c; c++)
		h = (h ^ (uint8_t)*c) * 16777619u;
	return [NSString stringWithFormat:@"5EE7C0DE-0000-4000-8000-0000%08X", h];
}

static void show(SCDynamicStoreRef st, NSString *ifname)
{
	NSString *svc = service_id(ifname);
	for (NSString *k in @[ @"State:/Network/Global/IPv4", @"State:/Network/Global/DNS",
			       [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", svc],
			       [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", svc],
			       [NSString stringWithFormat:@"State:/Network/Interface/%@/IPv4", ifname] ]) {
		id v = CFBridgingRelease(SCDynamicStoreCopyValue(st, (__bridge CFStringRef)k));
		printf("%s = %s\n", k.UTF8String, v ? [[v description] UTF8String] : "(none)");
	}
}

int main(int argc, char **argv)
{
	@autoreleasepool {
		const char *cmd = argc > 1 ? argv[1] : "up";
		NSString *ifname = argc > 2 ? @(argv[2]) : @"pdp_ip0";
		NSString *addr = @"192.168.7.2", *mask = @"255.255.255.0", *router = @"192.168.7.1";
		NSArray *servers = @[ @"223.5.5.5", @"114.114.114.114" ];
		if (!strcmp(cmd, "up") && argc > 2) {
			if (argc < 7) {
				fprintf(stderr, "usage: netsvc up IF ADDR MASK ROUTER DNS [DNS2]\n");
				return 2;
			}
			addr = @(argv[3]);
			mask = @(argv[4]);
			router = @(argv[5]);
			servers = argc > 7 ? @[ @(argv[6]), @(argv[7]) ] : @[ @(argv[6]) ];
		}
		SCDynamicStoreRef st = SCDynamicStoreCreate(NULL, CFSTR("netsvc"), NULL, NULL);
		if (!st) {
			printf("netsvc: no dynamic store: %s\n", SCErrorString(SCError()));
			return 1;
		}
		NSString *svc = service_id(ifname);
		NSString *k4 = [NSString stringWithFormat:@"State:/Network/Service/%@/IPv4", svc];
		NSString *kd = [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", svc];
		NSString *ki = [NSString stringWithFormat:@"State:/Network/Interface/%@/IPv4", ifname];
		NSString *ks = [NSString stringWithFormat:@"Setup:/Network/Service/%@", svc];
		if (!strcmp(cmd, "test")) {
			const char *tip = argc > 2 ? argv[2] : "223.5.5.5";
			int tport = argc > 3 ? atoi(argv[3]) : 53;
			unsigned int ifidx = if_nametoindex("pdp_ip0");
			int fd = socket(AF_INET, SOCK_STREAM, 0);
			if (ifidx) setsockopt(fd, IPPROTO_IP, IP_BOUND_IF, &ifidx, sizeof(ifidx));
			struct timeval tv = { 5, 0 };
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
			struct sockaddr_in sa; memset(&sa, 0, sizeof(sa));
			sa.sin_family = AF_INET; sa.sin_port = htons((uint16_t)tport);
			inet_pton(AF_INET, tip, &sa.sin_addr);
			struct timeval t0, t1; gettimeofday(&t0, NULL);
			int rc = connect(fd, (struct sockaddr *)&sa, sizeof(sa));
			gettimeofday(&t1, NULL);
			long ms = (t1.tv_sec - t0.tv_sec) * 1000L + (t1.tv_usec - t0.tv_usec) / 1000L;
			printf("netsvc test pdp_ip0 (idx=%u) -> %s:%d rc=%d errno=%d rtt=%ldms\n", ifidx, tip, tport, rc, rc ? errno : 0, ms);
			close(fd);
			return rc == 0 ? 0 : 1;
		}
		if (!strcmp(cmd, "show")) {
			show(st, ifname);
			return 0;
		}
		if (!strcmp(cmd, "down")) {
			SCDynamicStoreRemoveValue(st, (__bridge CFStringRef)k4);
			SCDynamicStoreRemoveValue(st, (__bridge CFStringRef)kd);
			SCDynamicStoreRemoveValue(st, (__bridge CFStringRef)ki);
			SCDynamicStoreRemoveValue(st, (__bridge CFStringRef)ks);
			printf("netsvc: %s removed\n", ifname.UTF8String);
			return 0;
		}
		NSMutableDictionary *ipv4 = [@{
			@"Addresses" : @[ addr ],
			@"SubnetMasks" : @[ mask ],
			@"Router" : router,
			@"InterfaceName" : ifname,
			@"ConfigMethod" : @"Manual",
		} mutableCopy];
		NSMutableDictionary *toSet = [@{
			k4 : ipv4,
			kd : @{ @"ServerAddresses" : servers },
			ki : @{ @"Addresses" : @[ addr ], @"SubnetMasks" : @[ mask ] },
		} mutableCopy];
		if ([ifname hasPrefix:@"pdp_ip"]) {
			/* Cellular ranks below Wi-Fi (en0): IPMonitor uses en0 when Wi-Fi is up,
			 * and automatically promotes pdp_ip0 when Wi-Fi disconnects! */
			ipv4[@"PrimaryRank"] = @"Last";
			toSet[ks] = @{ @"PrimaryRank" : @"Last", @"UserDefinedName" : @"Cellular" };
		}
		BOOL ok = SCDynamicStoreSetMultiple(st, (__bridge CFDictionaryRef)toSet, NULL, NULL);
		printf("netsvc: publish %s -> %s\n", ifname.UTF8String, ok ? "ok" : SCErrorString(SCError()));
		usleep(300000);
		show(st, ifname);
		return ok ? 0 : 1;
	}
}
