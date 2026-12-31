
#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>

typedef uint32_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_registry_entry_t;

static void ld_read_real_battery(int *cap_out, int *chg_out, int *ext_out)
{
	*cap_out = 50; *chg_out = 1; *ext_out = 1;
	static void *iok = NULL;
	static io_service_t (*fn_match_svc)(uint32_t, CFDictionaryRef) = NULL;
	static CFMutableDictionaryRef (*fn_matching)(const char *) = NULL;
	static CFTypeRef (*fn_get_prop)(io_registry_entry_t, CFStringRef, CFAllocatorRef, uint32_t) = NULL;
	static int (*fn_release)(io_object_t) = NULL;
	if (!iok) {
		iok = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
		if (iok) {
			fn_match_svc = dlsym(iok, "IOServiceGetMatchingService");
			fn_matching  = dlsym(iok, "IOServiceMatching");
			fn_get_prop  = dlsym(iok, "IORegistryEntryCreateCFProperty");
			fn_release   = dlsym(iok, "IOObjectRelease");
		}
	}
	if (!fn_match_svc || !fn_matching || !fn_get_prop || !fn_release) return;
	io_service_t svc = fn_match_svc(0, fn_matching("IOPMPowerSource"));
	if (!svc) svc = fn_match_svc(0, fn_matching("PolarisBatteryRuntime"));
	if (!svc) return;
	CFTypeRef v;
	int cur_cap = 50, max_cap = 100;
	v = fn_get_prop(svc, CFSTR("CurrentCapacity"), kCFAllocatorDefault, 0);
	if (v) {
		if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &cur_cap);
		CFRelease(v);
	}
	v = fn_get_prop(svc, CFSTR("MaxCapacity"), kCFAllocatorDefault, 0);
	if (v) {
		if (CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberIntType, &max_cap);
		CFRelease(v);
	}
	if (max_cap > 0 && cur_cap > 100) *cap_out = (cur_cap * 100) / max_cap;
	else *cap_out = cur_cap;
	if (*cap_out < 0) *cap_out = 0;
	if (*cap_out > 100) *cap_out = 100;
	v = fn_get_prop(svc, CFSTR("IsCharging"), kCFAllocatorDefault, 0);
	if (v) {
		if (CFGetTypeID(v) == CFBooleanGetTypeID()) *chg_out = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
		CFRelease(v);
	}
	v = fn_get_prop(svc, CFSTR("ExternalConnected"), kCFAllocatorDefault, 0);
	if (v) {
		if (CFGetTypeID(v) == CFBooleanGetTypeID()) *ext_out = CFBooleanGetValue((CFBooleanRef)v) ? 1 : 0;
		CFRelease(v);
	}
	fn_release(svc);
}

static void mux_trace_log(const char *tag, const void *data, size_t len)
{
	return; FILE *fp = fopen("/private/var/local/mux_trace.log", "a");
	if (!fp) return;
	fprintf(fp, "[%s len=%zu] ", tag, len);
	const uint8_t *p = (const uint8_t *)data;
	size_t n = len > 1024 ? 1024 : len;
	for (size_t i = 0; i < n; i++) {
		uint8_t c = p[i];
		fputc((c >= 32 && c < 127) ? c : '.', fp);
	}
	fputc('\n', fp);
	fclose(fp);
}

#include <sys/statvfs.h>
/* Built-in lightweight Apple Lockdown (port 62078) responder for usbmuxd / i4Tools / libimobiledevice */
static int ld_send_plist(int fd, const char *xml)
{
	uint32_t len = (uint32_t)strlen(xml);
	uint32_t nlen = htonl(len);
	if (write(fd, &nlen, 4) != 4) return -1;
	size_t off = 0;
	while (off < len) {
		ssize_t w = write(fd, xml + off, len - off);
		if (w <= 0) return -1;
		off += (size_t)w;
	}
	return 0;
}

static void ld_log_req(const char *req)
{
	FILE *f = fopen("/private/var/local/lockdown_stub.log", "a");
	if (!f) return;
	const char *r = strstr(req, "<key>Request</key>");
	const char *k = strstr(req, "<key>Key</key>");
	const char *d = strstr(req, "<key>Domain</key>");
	fprintf(f, "REQ: %.120s | KEY: %.80s | DOM: %.80s\n",
	        r ? r : "?", k ? k : "-", d ? d : "-");
	fclose(f);
}

static void *lockdown_worker(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	char req[16384];
	for (;;) {
		uint32_t nlen = 0;
		size_t got = 0;
		while (got < 4) {
			ssize_t r = read(fd, ((uint8_t *)&nlen) + got, 4 - got);
			if (r <= 0) goto out;
			got += (size_t)r;
		}
		uint32_t len = ntohl(nlen);
		if (len == 0 || len >= sizeof(req)) goto out;
		got = 0;
		while (got < len) {
			ssize_t r = read(fd, req + got, len - got);
			if (r <= 0) goto out;
			got += (size_t)r;
		}
		req[len] = 0;

		char resp[4096];
		if (strstr(req, "<string>QueryType</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
				"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
				"<plist version=\"1.0\"><dict>"
				"<key>Request</key><string>QueryType</string>"
				"<key>Type</key><string>com.apple.mobile.lockdown</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>Pair</string>") || strstr(req, "<string>ValidatePair</string>")) {
			const char *rname = strstr(req, "<string>ValidatePair</string>") ? "ValidatePair" : "Pair";
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EscrowBag</key><data>UE9MQVJJU0VTQ1JPVw==</data>"
				"<key>Request</key><string>%s</string>"
				"</dict></plist>\n", rname);
		} else if (strstr(req, "<string>StartSession</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EnableSessionSSL</key><false/>"
				"<key>Request</key><string>StartSession</string>"
				"<key>SessionID</key><string>CMI-SESSION-0001</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>StartService</string>") && strstr(req, "<string>com.apple.afc</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EnableServiceSSL</key><false/>"
				"<key>Port</key><integer>62080</integer>"
				"<key>Request</key><string>StartService</string>"
				"<key>Service</key><string>com.apple.afc</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>StartService</string>") && strstr(req, "<string>com.apple.mobile.installation_proxy</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EnableServiceSSL</key><false/>"
				"<key>Port</key><integer>62081</integer>"
				"<key>Request</key><string>StartService</string>"
				"<key>Service</key><string>com.apple.mobile.installation_proxy</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>StartService</string>") && strstr(req, "<string>com.apple.springboardservices</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EnableServiceSSL</key><false/>"
				"<key>Port</key><integer>62082</integer>"
				"<key>Request</key><string>StartService</string>"
				"<key>Service</key><string>com.apple.springboardservices</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>StartService</string>") && strstr(req, "<string>com.apple.mobile.screenshotr</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>EnableServiceSSL</key><false/>"
				"<key>Port</key><integer>62083</integer>"
				"<key>Request</key><string>StartService</string>"
				"<key>Service</key><string>com.apple.mobile.screenshotr</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>StopSession</string>")) {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>Request</key><string>StopSession</string>"
				"</dict></plist>\n");
		} else if (strstr(req, "<string>GetValue</string>")) {
			if (0) {
			} else if (strstr(req, "<string>DeveloperStatus</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>DeveloperStatus</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>Development</string></dict></plist>\n");
			} else if (strstr(req, "<string>ProductVersion</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ProductVersion</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>27.3</string></dict></plist>\n");
			} else if (strstr(req, "<string>ProductType</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ProductType</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>iPhone14,4</string></dict></plist>\n");
			} else if (strstr(req, "<string>BuildVersion</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>BuildVersion</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>24C69</string></dict></plist>\n");
			} else if (strstr(req, "<string>DeviceName</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>DeviceName</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>Xiaomi Mi 10 Pro</string></dict></plist>\n");
			} else if (strstr(req, "<string>UniqueDeviceID</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>UniqueDeviceID</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>00008030-001234567890001E</string></dict></plist>\n");
			} else if (strstr(req, "<string>ActivationState</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ActivationState</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>Activated</string></dict></plist>\n");
			} else if (strstr(req, "<string>HardwareModel</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>HardwareModel</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>D16AP</string></dict></plist>\n");
			} else if (strstr(req, "<string>CPUArchitecture</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>CPUArchitecture</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>arm64e</string></dict></plist>\n");
			} else if (strstr(req, "<string>SerialNumber</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>SerialNumber</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>CMI8250IOS27</string></dict></plist>\n");
			} else if (strstr(req, "<string>DeviceClass</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>DeviceClass</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>iPhone</string></dict></plist>\n");
			} else if (strstr(req, "<string>ProductName</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ProductName</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>iPhone OS</string></dict></plist>\n");
			} else if (strstr(req, "<string>WiFiAddress</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>WiFiAddress</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>02:50:4f:4c:41:52</string></dict></plist>\n");
			} else if (strstr(req, "<string>BluetoothAddress</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>BluetoothAddress</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>02:50:4f:4c:41:53</string></dict></plist>\n");
			} else if (strstr(req, "<string>ModelNumber</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ModelNumber</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>MLK53</string></dict></plist>\n");
			} else if (strstr(req, "<string>RegionInfo</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>RegionInfo</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>CH/A</string></dict></plist>\n");
			} else if (strstr(req, "<string>RegulatoryModelNumber</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>RegulatoryModelNumber</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>A2629</string></dict></plist>\n");
			} else if (strstr(req, "<string>HardwarePlatform</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>HardwarePlatform</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>t8110</string></dict></plist>\n");
			} else if (strstr(req, "<string>FirmwareVersion</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>FirmwareVersion</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>iBoot-12377.121.6</string></dict></plist>\n");
			} else if (strstr(req, "<string>ChipID</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>ChipID</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><integer>33040</integer></dict></plist>\n");
			} else if (strstr(req, "<string>BoardId</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>BoardId</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><integer>12</integer></dict></plist>\n");
			} else if (strstr(req, "<string>DevicePublicKey</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>DevicePublicKey</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><data>UE9MQVJJU1BVQktFWQ==</data></dict></plist>\n");
			} else if (strstr(req, "<string>com.apple.disk_usage</string>")) {
				unsigned long long tot = 64000000000ULL, avail = 32000000000ULL;
				struct statvfs st;
				if (statvfs("/private/var", &st) == 0) {
					tot = (unsigned long long)st.f_blocks * (unsigned long long)st.f_frsize;
					avail = (unsigned long long)st.f_bavail * (unsigned long long)st.f_frsize;
				}
				if (tot < 200000000000ULL) tot = 256000000000ULL;
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Domain</key><string>com.apple.disk_usage</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><dict>"
					"<key>TotalDiskCapacity</key><integer>%llu</integer>"
					"<key>TotalSystemCapacity</key><integer>12000000000</integer>"
					"<key>TotalSystemAvailable</key><integer>2000000000</integer>"
					"<key>TotalDataCapacity</key><integer>%llu</integer>"
					"<key>TotalDataAvailable</key><integer>%llu</integer>"
					"<key>AmountDataAvailable</key><integer>%llu</integer>"
					"</dict></dict></plist>\n", tot, tot, avail, avail);
			} else if (strstr(req, "<string>com.apple.mobile.battery</string>")) {
				int bcap = 50, bchg = 1, bext = 1;
				ld_read_real_battery(&bcap, &bchg, &bext);
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Domain</key><string>com.apple.mobile.battery</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><dict>"
					"<key>BatteryCurrentCapacity</key><integer>%d</integer>"
					"<key>BatteryIsCharging</key>%s"
					"<key>ExternalChargeCapable</key>%s"
					"<key>ExternalConnected</key>%s"
					"<key>FullyCharged</key>%s"
					"<key>GasGaugeCapability</key><true/>"
					"<key>HasBattery</key><true/>"
					"</dict></dict></plist>\n",
					bcap, bchg ? "<true/>" : "<false/>",
					bext ? "<true/>" : "<false/>",
					bext ? "<true/>" : "<false/>",
					(bcap >= 100) ? "<true/>" : "<false/>");
			} else if (strstr(req, "<string>DeviceEnclosureColor</string>") || strstr(req, "<string>DeviceColor</string>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Key</key><string>DeviceEnclosureColor</string>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><string>1</string></dict></plist>\n");
			} else if (strstr(req, "<key>Key</key>")) {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Error</key><string>MissingValue</string>"
					"<key>Request</key><string>GetValue</string></dict></plist>\n");
			} else {
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>Request</key><string>GetValue</string>"
					"<key>Value</key><dict>"
					"<key>ActivationState</key><string>Activated</string>"
					"<key>BuildVersion</key><string>24C69</string>"
					"<key>CPUArchitecture</key><string>arm64e</string>"
					"<key>DeviceClass</key><string>iPhone</string>"
					"<key>DeviceColor</key><string>1</string>"
					"<key>DeviceName</key><string>Xiaomi Mi 10 Pro</string>"
					"<key>HardwareModel</key><string>D16AP</string>"
					"<key>HostAttached</key><true/>"
					"<key>PasswordProtected</key><false/>"
					"<key>ProductName</key><string>iPhone OS</string>"
					"<key>ProductType</key><string>iPhone14,4</string>"
					"<key>ProductVersion</key><string>27.3</string>"
					"<key>SerialNumber</key><string>CMI8250IOS27</string>"
					"<key>TrustedHostAttached</key><true/>"
					"<key>BluetoothAddress</key><string>02:50:4f:4c:41:53</string>"
					"<key>BoardId</key><integer>12</integer>"
					"<key>ChipID</key><integer>33040</integer>"
					"<key>DeviceEnclosureColor</key><string>1</string>"
					"<key>FirmwareVersion</key><string>iBoot-12377.121.6</string>"
					"<key>HardwarePlatform</key><string>t8110</string>"
					"<key>ModelNumber</key><string>MLK53</string>"
					"<key>RegionInfo</key><string>CH/A</string>"
					"<key>RegulatoryModelNumber</key><string>A2629</string>"
					"<key>TimeIntervalSince1970</key><real>%ld</real>"
					"<key>UniqueChipID</key><integer>123456789012345</integer>"
					"<key>UniqueDeviceID</key><string>00008030-001234567890001E</string>"
					"<key>WiFiAddress</key><string>02:50:4f:4c:41:52</string>"
					"</dict></dict></plist>\n", (long)time(NULL));
			}
		} else if (strstr(req, "<string>StartService</string>")) {
			mux_trace_log("STARTSVC", req, len);
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>Error</key><string>InvalidService</string>"
				"<key>Request</key><string>StartService</string></dict></plist>\n");
		} else {
			snprintf(resp, sizeof(resp),
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>Error</key><string>InvalidRequest</string></dict></plist>\n");
		}
		if (ld_send_plist(fd, resp) < 0)
			break;
	}
out:
	close(fd);
	return NULL;
}

static int start_builtin_lockdown_pair(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0)
		return -1;
	int *arg = malloc(sizeof(int));
	if (!arg) { close(sv[0]); close(sv[1]); return -1; }
	*arg = sv[1];
	pthread_t th;
	if (pthread_create(&th, NULL, lockdown_worker, arg) == 0) {
		pthread_detach(th);
		return sv[0];
	}
	free(arg);
	close(sv[0]);
	close(sv[1]);
	return -1;
}
