#include <stdbool.h>
/* Built-in real Apple installation_proxy (port 62081) reading real Info.plist & icons */
#include <CoreFoundation/CoreFoundation.h>
#include <sys/stat.h>

typedef struct {
	char bid[160];
	char name[160];
	char exec_name[128];
	char short_ver[64];
	char ver[64];
	char path[384];
	char app_type[16];
	uint64_t static_size;
} AppEntry;

#define MAX_APP_ENTRIES 128
static AppEntry g_apps[MAX_APP_ENTRIES];
static int g_app_count = 0;
static pthread_mutex_t g_apps_lock = PTHREAD_MUTEX_INITIALIZER;

static int ip_send_plist(int fd, const char *xml)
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

static void ip_xml_escape(const char *src, char *dst, size_t max)
{
	size_t o = 0;
	for (; *src && o + 6 < max; src++) {
		if (*src == '&') { memcpy(dst + o, "&amp;", 5); o += 5; }
		else if (*src == '<') { memcpy(dst + o, "&lt;", 4); o += 4; }
		else if (*src == '>') { memcpy(dst + o, "&gt;", 4); o += 4; }
		else dst[o++] = *src;
	}
	dst[o] = 0;
}

static void cf_get_str(CFDictionaryRef dict, CFStringRef key, char *out, size_t max)
{
	out[0] = 0;
	if (!dict) return;
	CFTypeRef val = CFDictionaryGetValue(dict, key);
	if (val && CFGetTypeID(val) == CFStringGetTypeID()) {
		CFStringGetCString((CFStringRef)val, out, (CFIndex)max, kCFStringEncodingUTF8);
	}
}

static uint64_t ip_dir_size_shallow(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) return 1048576;
	struct dirent *de;
	uint64_t total = 0;
	char p[512];
	struct stat st;
	while ((de = readdir(d)) != NULL) {
		if (de->d_name[0] == '.') continue;
		snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if (lstat(p, &st) == 0 && S_ISREG(st.st_mode))
			total += (uint64_t)st.st_size;
	}
	closedir(d);
	return total > 0 ? total : 1048576;
}

static void ip_scan_one_app(const char *app_path, const char *fallback_name, const char *app_type, int filter_hidden)
{
	if (g_app_count >= MAX_APP_ENTRIES) return;
	char plist_path[512];
	snprintf(plist_path, sizeof(plist_path), "%s/Info.plist", app_path);
	int fd = open(plist_path, O_RDONLY);
	if (fd < 0) return;
	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size <= 0 || st.st_size > 512 * 1024) {
		close(fd);
		return;
	}
	uint8_t *buf = malloc((size_t)st.st_size);
	if (!buf) { close(fd); return; }
	ssize_t rd = read(fd, buf, (size_t)st.st_size);
	close(fd);
	if (rd != st.st_size) { free(buf); return; }

	CFDataRef data = CFDataCreate(kCFAllocatorDefault, buf, rd);
	free(buf);
	CFPropertyListRef pl = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
	if (data) CFRelease(data);
	if (!pl || CFGetTypeID(pl) != CFDictionaryGetTypeID()) {
		if (pl) CFRelease(pl);
		return;
	}
	CFDictionaryRef dict = (CFDictionaryRef)pl;

	if (filter_hidden) {
		CFTypeRef tags = CFDictionaryGetValue(dict, CFSTR("SBAppTags"));
		if (tags && CFGetTypeID(tags) == CFArrayGetTypeID()) {
			CFIndex n = CFArrayGetCount((CFArrayRef)tags);
			for (CFIndex i = 0; i < n; i++) {
				CFTypeRef item = CFArrayGetValueAtIndex((CFArrayRef)tags, i);
				if (item && CFGetTypeID(item) == CFStringGetTypeID() &&
				    CFStringCompare((CFStringRef)item, CFSTR("hidden"), 0) == kCFCompareEqualTo) {
					CFRelease(pl);
					return;
				}
			}
		}
		/* Skip internal *ViewService / *UIService apps without icons */
		if (strstr(fallback_name, "ViewService") || strstr(fallback_name, "UIService") ||
		    strstr(fallback_name, "Overlay") || strstr(fallback_name, "Extension")) {
			CFRelease(pl);
			return;
		}
	}

	AppEntry *e = &g_apps[g_app_count];
	memset(e, 0, sizeof(*e));
	cf_get_str(dict, CFSTR("CFBundleIdentifier"), e->bid, sizeof(e->bid));
	cf_get_str(dict, CFSTR("CFBundleDisplayName"), e->name, sizeof(e->name));
	if (!e->name[0]) cf_get_str(dict, CFSTR("CFBundleName"), e->name, sizeof(e->name));
	if (!e->name[0]) strncpy(e->name, fallback_name, sizeof(e->name) - 1);
	cf_get_str(dict, CFSTR("CFBundleExecutable"), e->exec_name, sizeof(e->exec_name));
	if (!e->exec_name[0]) strncpy(e->exec_name, fallback_name, sizeof(e->exec_name) - 1);
	cf_get_str(dict, CFSTR("CFBundleShortVersionString"), e->short_ver, sizeof(e->short_ver));
	if (!e->short_ver[0]) strcpy(e->short_ver, "1.0");
	cf_get_str(dict, CFSTR("CFBundleVersion"), e->ver, sizeof(e->ver));
	if (!e->ver[0]) strcpy(e->ver, "1");
	strncpy(e->path, app_path, sizeof(e->path) - 1);
	strncpy(e->app_type, app_type, sizeof(e->app_type) - 1);
	CFRelease(pl);

	if (!e->bid[0]) return;
	{
		char ex[512]; struct stat est;
		snprintf(ex, sizeof(ex), "%s/%s", app_path, e->exec_name);
		e->static_size = (stat(ex, &est) == 0 && est.st_size > 0) ? (uint64_t)est.st_size : 1048576;
	}
	g_app_count++;
}

static void ip_refresh_apps_force(int force)
{
	pthread_mutex_lock(&g_apps_lock);
	if (!force && g_app_count > 0) { pthread_mutex_unlock(&g_apps_lock); return; }
	g_app_count = 0;

	/* 1. Scan real User apps in official MCM Bundle containers + legacy /private/var/local/Apps */
	const char *user_roots[2] = { "/private/var/containers/Bundle/Application", "/private/var/local/Apps" };
	for (int r = 0; r < 2; r++) {
		DIR *ud = opendir(user_roots[r]);
		if (!ud) continue;
		struct dirent *u;
		while ((u = readdir(ud)) != NULL) {
			if (u->d_name[0] == '.' || strncmp(u->d_name, "_staging_", 9) == 0) continue;
			char sub[384];
			snprintf(sub, sizeof(sub), "%s/%s", user_roots[r], u->d_name);
			DIR *sd = opendir(sub);
			if (!sd) continue;
			struct dirent *de;
			while ((de = readdir(sd)) != NULL) {
				size_t nl = strlen(de->d_name);
				if (nl < 5 || strcmp(de->d_name + nl - 4, ".app") != 0) continue;
				char full[512], fb[128], ph[560];
				snprintf(full, sizeof(full), "%s/%s", sub, de->d_name);
				snprintf(ph, sizeof(ph), "%s/PlaceholderEntitlements.plist", full);
				if (access(ph, F_OK) == 0) continue;
				size_t cl = nl - 4; if (cl >= sizeof(fb)) cl = sizeof(fb) - 1;
				memcpy(fb, de->d_name, cl); fb[cl] = 0;
				ip_scan_one_app(full, fb, "User", 0);
			}
			closedir(sd);
		}
		closedir(ud);
	}

	/* 2. Scan visible System apps in /Applications */
	DIR *d = opendir("/Applications");
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			size_t nl = strlen(de->d_name);
			if (nl < 5 || strcmp(de->d_name + nl - 4, ".app") != 0) continue;
			char full[512], fb[128];
			snprintf(full, sizeof(full), "/Applications/%s", de->d_name);
			size_t cl = nl - 4; if (cl >= sizeof(fb)) cl = sizeof(fb) - 1;
			memcpy(fb, de->d_name, cl); fb[cl] = 0;
			ip_scan_one_app(full, fb, "System", 1);
		}
		closedir(d);
	}
	pthread_mutex_unlock(&g_apps_lock);
}

static int ip_find_app_path(const char *bid, char *out, size_t max)
{
	pthread_mutex_lock(&g_apps_lock);
	if (g_app_count == 0) {
		pthread_mutex_unlock(&g_apps_lock);
		ip_refresh_apps_force(0);
		pthread_mutex_lock(&g_apps_lock);
	}
	for (int i = 0; i < g_app_count; i++) {
		if (strcmp(g_apps[i].bid, bid) == 0) {
			strncpy(out, g_apps[i].path, max - 1);
			out[max - 1] = 0;
			pthread_mutex_unlock(&g_apps_lock);
			return 1;
		}
	}
	pthread_mutex_unlock(&g_apps_lock);
	return 0;
}

static void ip_send_browse(int fd, int want_user_only)
{
	ip_refresh_apps_force(0);
	AppEntry *snap = malloc(sizeof(g_apps));
	if (!snap) return;
	pthread_mutex_lock(&g_apps_lock);
	int cnt = g_app_count;
	memcpy(snap, g_apps, (size_t)cnt * sizeof(AppEntry));
	pthread_mutex_unlock(&g_apps_lock);

	int total = 0;
	for (int i = 0; i < cnt; i++) {
		if (!want_user_only || strcmp(snap[i].app_type, "User") == 0) total++;
	}
	int fallback_all = (want_user_only && total == 0);
	if (fallback_all) total = cnt;

	size_t cap = 512 * 1024;
	char *buf = malloc(cap);
	if (buf && total > 0) {
		size_t off = (size_t)snprintf(buf, cap,
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
			"<key>CurrentAmount</key><integer>%d</integer>"
			"<key>CurrentIndex</key><integer>0</integer>"
			"<key>CurrentList</key><array>", total);
		for (int i = 0; i < cnt; i++) {
			AppEntry *e = &snap[i];
			if (!fallback_all && want_user_only && strcmp(e->app_type, "User") != 0) continue;
			if (off + 2048 >= cap) break;
			char eb[256], en[256], ee[256], esv[128], ev[128], ep[512];
			ip_xml_escape(e->bid, eb, sizeof(eb));
			ip_xml_escape(e->name, en, sizeof(en));
			ip_xml_escape(e->exec_name, ee, sizeof(ee));
			ip_xml_escape(e->short_ver, esv, sizeof(esv));
			ip_xml_escape(e->ver, ev, sizeof(ev));
			ip_xml_escape(e->path, ep, sizeof(ep));
			off += (size_t)snprintf(buf + off, cap - off,
				"<dict>"
				"<key>ApplicationType</key><string>%s</string>"
				"<key>CFBundleDisplayName</key><string>%s</string>"
				"<key>CFBundleExecutable</key><string>%s</string>"
				"<key>CFBundleIdentifier</key><string>%s</string>"
				"<key>CFBundleName</key><string>%s</string>"
				"<key>CFBundleShortVersionString</key><string>%s</string>"
				"<key>CFBundleVersion</key><string>%s</string>"
				"<key>Path</key><string>%s</string>"
				"<key>StaticDiskUsage</key><integer>%llu</integer>"
				"<key>DynamicDiskUsage</key><integer>0</integer>"
				"</dict>",
				fallback_all ? "User" : e->app_type, en, ee, eb, en, esv, ev, ep,
				(unsigned long long)e->static_size);
		}
		off += (size_t)snprintf(buf + off, cap - off,
			"</array><key>Status</key><string>BrowsingApplications</string>"
			"<key>Total</key><integer>%d</integer></dict></plist>\n", total);
		ip_send_plist(fd, buf);
	}
	free(buf);
	free(snap);
}

static void ip_send_lookup(int fd)
{
	ip_refresh_apps_force(0);
	size_t cap = 512 * 1024;
	char *buf = malloc(cap);
	if (!buf) return;
	size_t off = (size_t)snprintf(buf, cap,
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
		"<key>LookupResult</key><dict>");
	pthread_mutex_lock(&g_apps_lock);
	for (int i = 0; i < g_app_count; i++) {
		AppEntry *e = &g_apps[i];
		if (off + 2048 >= cap) break;
		char eb[256], en[256], ee[256], esv[128], ev[128], ep[512];
		ip_xml_escape(e->bid, eb, sizeof(eb));
		ip_xml_escape(e->name, en, sizeof(en));
		ip_xml_escape(e->exec_name, ee, sizeof(ee));
		ip_xml_escape(e->short_ver, esv, sizeof(esv));
		ip_xml_escape(e->ver, ev, sizeof(ev));
		ip_xml_escape(e->path, ep, sizeof(ep));
		off += (size_t)snprintf(buf + off, cap - off,
			"<key>%s</key><dict>"
			"<key>ApplicationType</key><string>%s</string>"
			"<key>CFBundleDisplayName</key><string>%s</string>"
			"<key>CFBundleExecutable</key><string>%s</string>"
			"<key>CFBundleIdentifier</key><string>%s</string>"
			"<key>CFBundleName</key><string>%s</string>"
			"<key>CFBundleShortVersionString</key><string>%s</string>"
			"<key>CFBundleVersion</key><string>%s</string>"
			"<key>Path</key><string>%s</string>"
			"<key>StaticDiskUsage</key><integer>%llu</integer>"
			"<key>DynamicDiskUsage</key><integer>0</integer>"
			"</dict>",
			eb, e->app_type, en, ee, eb, en, esv, ev, ep, (unsigned long long)e->static_size);
	}
	pthread_mutex_unlock(&g_apps_lock);
	off += (size_t)snprintf(buf + off, cap - off,
		"</dict><key>Status</key><string>Complete</string></dict></plist>\n");
	ip_send_plist(fd, buf);
	free(buf);
}


#include <zlib.h>

static void ip_mkdirs(const char *path)
{
	char tmp[1024];
	strncpy(tmp, path, sizeof(tmp) - 1);
	tmp[sizeof(tmp) - 1] = 0;
	for (char *p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(tmp, 0755);
			*p = '/';
		}
	}
	mkdir(tmp, 0755);
}

static int ip_rm_rf(const char *path)
{
	struct stat st;
	if (lstat(path, &st) < 0) return -1;
	if (!S_ISDIR(st.st_mode)) return unlink(path);
	DIR *d = opendir(path);
	if (!d) return -1;
	struct dirent *de;
	char sub[1024];
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
		ip_rm_rf(sub);
	}
	closedir(d);
	return rmdir(path);
}

static uint16_t rd16le(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32le(const uint8_t *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t rd64le(const uint8_t *p) { return (uint64_t)rd32le(p) | ((uint64_t)rd32le(p + 4) << 32); }

static int ip_write_all(int fd, const uint8_t *buf, size_t len)
{
	while (len > 0) {
		ssize_t w = write(fd, buf, len);
		if (w <= 0) return -1;
		buf += w;
		len -= (size_t)w;
	}
	return 0;
}

static void ip_send_progress(int fd, const char *status, int pct);

/* Streaming 64-bit ZIP/ZIP64 extractor for Payload/*.app (handles multi-GB IPAs with 512 KB RAM) */
static int ip_extract_ipa(const char *ipa_path, const char *dst_dir, char *out_app_dir, size_t out_max, int progress_fd)
{
	out_app_dir[0] = 0;
	struct stat st;
	if (stat(ipa_path, &st) < 0) return -1;
	if (S_ISDIR(st.st_mode)) {
		/* Unpacked directory uploaded by i4Tools (e.g. PublicStaging/<id>/Payload/*.app) */
		char search_dir[1024];
		snprintf(search_dir, sizeof(search_dir), "%s/Payload", ipa_path);
		DIR *d = opendir(search_dir);
		if (!d) {
			snprintf(search_dir, sizeof(search_dir), "%s", ipa_path);
			d = opendir(search_dir);
		}
		if (!d) return -1;
		struct dirent *de;
		char src_app[1024] = {0}, app_name[256] = {0};
		while ((de = readdir(d)) != NULL) {
			size_t nl = strlen(de->d_name);
			if (nl > 4 && strcmp(de->d_name + nl - 4, ".app") == 0) {
				snprintf(src_app, sizeof(src_app), "%s/%s", search_dir, de->d_name);
				snprintf(app_name, sizeof(app_name), "%s", de->d_name);
				break;
			}
		}
		closedir(d);
		if (!src_app[0]) return -1;
		ip_mkdirs(dst_dir);
		char dst_app[1024];
		snprintf(dst_app, sizeof(dst_app), "%s/%s", dst_dir, app_name);
		if (rename(src_app, dst_app) != 0) return -1;
		char plist_p[1024];
		snprintf(plist_p, sizeof(plist_p), "%s/Info.plist", dst_app);
		int pfd = open(plist_p, O_RDONLY);
		if (pfd >= 0) {
			struct stat pst;
			if (fstat(pfd, &pst) == 0 && pst.st_size > 0 && pst.st_size < 262144) {
				uint8_t *pb = malloc((size_t)pst.st_size);
				if (pb && read(pfd, pb, (size_t)pst.st_size) == pst.st_size) {
					CFDataRef dref = CFDataCreateWithBytesNoCopy(NULL, pb, pst.st_size, kCFAllocatorNull);
					if (dref) {
						CFPropertyListRef pl = CFPropertyListCreateWithData(NULL, dref, kCFPropertyListImmutable, NULL, NULL);
						if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
							CFStringRef ex = CFDictionaryGetValue((CFDictionaryRef)pl, CFSTR("CFBundleExecutable"));
							char exec_name[256] = {0};
							if (ex && CFGetTypeID(ex) == CFStringGetTypeID() &&
							    CFStringGetCString(ex, exec_name, sizeof(exec_name), kCFStringEncodingUTF8) && exec_name[0]) {
								char exec_p[1024];
								snprintf(exec_p, sizeof(exec_p), "%s/%s", dst_app, exec_name);
								chmod(exec_p, 0755);
							}
						}
						if (pl) CFRelease(pl);
						CFRelease(dref);
					}
				}
				free(pb);
			}
			close(pfd);
		}
		snprintf(out_app_dir, out_max, "%s", dst_app);
		return 0;
	}

	int fd = open(ipa_path, O_RDONLY);
	if (fd < 0) return -1;
	if (fstat(fd, &st) < 0 || st.st_size < 22) { close(fd); return -1; }
	uint64_t fsz = (uint64_t)st.st_size;

	/* Find EOCD in last 65KB */
	size_t tail_sz = fsz > 65557ULL ? 65557u : (size_t)fsz;
	uint8_t *tail = malloc(tail_sz);
	if (!tail) { close(fd); return -1; }
	if (pread(fd, tail, tail_sz, (off_t)(fsz - tail_sz)) != (ssize_t)tail_sz) { free(tail); close(fd); return -1; }

	ssize_t eocd = -1;
	for (ssize_t i = (ssize_t)tail_sz - 22; i >= 0; i--) {
		if (rd32le(tail + i) == 0x06054b50u) { eocd = i; break; }
	}
	if (eocd < 0) { free(tail); close(fd); return -1; }
	uint64_t cd_size = rd32le(tail + eocd + 12);
	uint64_t cd_off  = rd32le(tail + eocd + 16);

	/* Check for ZIP64 EOCD Locator (20 bytes immediately before EOCD) */
	if (eocd >= 20 && rd32le(tail + eocd - 20) == 0x07064b50u) {
		uint64_t z64_off = rd64le(tail + eocd - 12);
		uint8_t z64[56];
		if (z64_off + 56 <= fsz && pread(fd, z64, 56, (off_t)z64_off) == 56 && rd32le(z64) == 0x06064b50u) {
			cd_size = rd64le(z64 + 40);
			cd_off  = rd64le(z64 + 48);
		}
	}
	free(tail);

	if (cd_size == 0 || cd_size > (64ULL << 20) || cd_off + cd_size > fsz) { close(fd); return -1; }
	uint8_t *cd = malloc((size_t)cd_size);
	if (!cd) { close(fd); return -1; }
	if (pread(fd, cd, (size_t)cd_size, (off_t)cd_off) != (ssize_t)cd_size) { free(cd); close(fd); return -1; }

	const size_t CHUNK = 256u * 1024u;
	uint8_t *inbuf  = malloc(CHUNK);
	uint8_t *outbuf = malloc(CHUNK);
	if (!inbuf || !outbuf) { free(inbuf); free(outbuf); free(cd); close(fd); return -1; }

	ip_mkdirs(dst_dir);
	uint64_t pos = 0;
	int extracted = 0;
	time_t last_prog = time(NULL);

	while (pos + 46 <= cd_size) {
		if (rd32le(cd + pos) != 0x02014b50u) break;
		uint16_t method  = rd16le(cd + pos + 10);
		uint64_t csize   = rd32le(cd + pos + 20);
		uint64_t usize   = rd32le(cd + pos + 24);
		uint16_t nlen    = rd16le(cd + pos + 28);
		uint16_t elen    = rd16le(cd + pos + 30);
		uint16_t clen    = rd16le(cd + pos + 32);
		uint32_t extattr = rd32le(cd + pos + 38);
		uint64_t lhoff   = rd32le(cd + pos + 42);
		if (pos + 46 + nlen + elen + clen > cd_size) break;

		/* Parse ZIP64 extra field (0x0001) if any 32-bit field is 0xFFFFFFFF */
		if (elen >= 4 && (usize == 0xFFFFFFFFULL || csize == 0xFFFFFFFFULL || lhoff == 0xFFFFFFFFULL)) {
			const uint8_t *ex = cd + pos + 46 + nlen;
			size_t ep = 0;
			while (ep + 4 <= elen) {
				uint16_t hid = rd16le(ex + ep);
				uint16_t hsz = rd16le(ex + ep + 2);
				ep += 4;
				if (ep + hsz > elen) break;
				if (hid == 0x0001u) {
					size_t z = 0;
					if (usize == 0xFFFFFFFFULL && z + 8 <= hsz) { usize = rd64le(ex + ep + z); z += 8; }
					if (csize == 0xFFFFFFFFULL && z + 8 <= hsz) { csize = rd64le(ex + ep + z); z += 8; }
					if (lhoff == 0xFFFFFFFFULL && z + 8 <= hsz) { lhoff = rd64le(ex + ep + z); z += 8; }
					break;
				}
				ep += hsz;
			}
		}

		char name[512];
		size_t nl = nlen < sizeof(name) - 1 ? nlen : sizeof(name) - 1;
		memcpy(name, cd + pos + 46, nl);
		name[nl] = 0;
		pos += 46 + nlen + elen + clen;

		if (progress_fd >= 0) {
			time_t now = time(NULL);
			if (now - last_prog >= 2) {
				int pct = 35 + (int)((pos * 43ULL) / cd_size);
				if (pct > 78) pct = 78;
				ip_send_progress(progress_fd, "ExtractingPackage", pct);
				last_prog = now;
			}
		}

		if (strncmp(name, "Payload/", 8) != 0 || strstr(name, "..")) continue;
		const char *rel = name + 8;
		if (!rel[0]) continue;

		if (!out_app_dir[0]) {
			const char *sl = strchr(rel, 0x2f);
			if (sl && (sl - rel) > 4 && memcmp(sl - 4, ".app", 4) == 0) {
				snprintf(out_app_dir, out_max, "%s/%.*s", dst_dir, (int)(sl - rel), rel);
			}
		}

		char outp[1024];
		snprintf(outp, sizeof(outp), "%s/%s", dst_dir, rel);
		if (rel[strlen(rel) - 1] == 0x2f) {
			ip_mkdirs(outp);
			continue;
		}
		char *last_sl = strrchr(outp, 0x2f);
		if (last_sl) { *last_sl = 0; ip_mkdirs(outp); *last_sl = 0x2f; }

		uint8_t lh[30];
		if (lhoff + 30 > fsz || pread(fd, lh, 30, (off_t)lhoff) != 30 || rd32le(lh) != 0x04034b50u) continue;
		uint64_t data_off = lhoff + 30ULL + rd16le(lh + 26) + rd16le(lh + 28);
		if (data_off + csize > fsz) continue;

		/* Handle Unix symlinks (e.g. inside *.framework) */
		uint16_t umode = (uint16_t)((extattr >> 16) & 0xFFFFu);
		if ((umode & 0xF000u) == 0xA000u && usize > 0 && usize < 1024 && csize < 2048) {
			char target[1024];
			size_t tlen = 0;
			if (method == 0 && pread(fd, target, (size_t)csize, (off_t)data_off) == (ssize_t)csize) {
				tlen = (size_t)csize;
			} else if (method == 8 && pread(fd, inbuf, (size_t)csize, (off_t)data_off) == (ssize_t)csize) {
				z_stream zs; memset(&zs, 0, sizeof(zs));
				zs.next_in = inbuf; zs.avail_in = (uInt)csize;
				zs.next_out = (Bytef *)target; zs.avail_out = sizeof(target) - 1;
				if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
					inflate(&zs, Z_FINISH);
					tlen = zs.total_out;
					inflateEnd(&zs);
				}
			}
			if (tlen > 0 && tlen < sizeof(target)) {
				target[tlen] = 0;
				unlink(outp);
				symlink(target, outp);
				extracted++;
				continue;
			}
		}

		int ofd = open(outp, O_WRONLY | O_CREAT | O_TRUNC, 0755);
		if (ofd < 0) continue;

		if (method == 0) {
			uint64_t rem = csize, cur = data_off;
			int ok = 1;
			while (rem > 0) {
				size_t take = rem > CHUNK ? CHUNK : (size_t)rem;
				if (pread(fd, inbuf, take, (off_t)cur) != (ssize_t)take || ip_write_all(ofd, inbuf, take) < 0) {
					ok = 0; break;
				}
				cur += take;
				rem -= take;
			}
			if (ok) extracted++;
		} else if (method == 8) {
			z_stream zs;
			memset(&zs, 0, sizeof(zs));
			if (inflateInit2(&zs, -MAX_WBITS) == Z_OK) {
				uint64_t rem = csize, cur = data_off;
				int zret = Z_OK, ok = 1;
				while (rem > 0 && zret != Z_STREAM_END) {
					size_t take = rem > CHUNK ? CHUNK : (size_t)rem;
					if (pread(fd, inbuf, take, (off_t)cur) != (ssize_t)take) { ok = 0; break; }
					cur += take;
					rem -= take;
					zs.next_in = inbuf;
					zs.avail_in = (uInt)take;
					do {
						zs.next_out = outbuf;
						zs.avail_out = (uInt)CHUNK;
						zret = inflate(&zs, Z_NO_FLUSH);
						if (zret != Z_OK && zret != Z_STREAM_END) { ok = 0; break; }
						size_t have = CHUNK - zs.avail_out;
						if (have > 0 && ip_write_all(ofd, outbuf, have) < 0) { ok = 0; break; }
					} while (zs.avail_out == 0 && zret != Z_STREAM_END);
					if (!ok) break;
				}
				inflateEnd(&zs);
				if (ok) extracted++;
			}
		}
		close(ofd);
	}
	free(inbuf);
	free(outbuf);
	free(cd);
	close(fd);
	return (extracted > 0 && out_app_dir[0]) ? 0 : -1;
}

static void ip_send_progress(int fd, const char *status, int pct)
{
	char buf[512];
	snprintf(buf, sizeof(buf),
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
		"<key>PercentComplete</key><integer>%d</integer>"
		"<key>Status</key><string>%s</string></dict></plist>\n", pct, status);
	ip_send_plist(fd, buf);
}


#include <objc/runtime.h>
#include <objc/message.h>

static void ip_gen_uuid_str(char out[40])
{
	uint8_t b[16];
	arc4random_buf(b, sizeof(b));
	b[6] = (uint8_t)((b[6] & 0x0Fu) | 0x40u); /* v4 */
	b[8] = (uint8_t)((b[8] & 0x3Fu) | 0x80u); /* RFC 4122 */
	snprintf(out, 40, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
		b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7],
		b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

static void ip_write_mcm_meta(const char *dir, const char *bid, const char *uuid, int content_class)
{
	char mp[1024];
	snprintf(mp, sizeof(mp), "%s/.com.apple.mobile_container_manager.metadata.plist", dir);
	if (access(mp, F_OK) == 0) return;
	char xml[1536];
	int n = snprintf(xml, sizeof(xml),
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
		"<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
		"<plist version=\"1.0\"><dict>"
		"<key>MCMMetadataContentClass</key><integer>%d</integer>"
		"<key>MCMMetadataCreator</key><string>com.apple.lsd</string>"
		"<key>MCMMetadataIdentifier</key><string>%s</string>"
		"<key>MCMMetadataInfo</key><dict><key>com.apple.MobileInstallation.ContentProtectionClass</key><integer>-1</integer></dict>"
		"<key>MCMMetadataSchemaVersion</key><integer>1</integer>"
		"<key>MCMMetadataUUID</key><string>%s</string>"
		"<key>MCMMetadataUserIdentity</key><dict>"
		"<key>personaUniqueString</key><string>FEEDEEEE-DDDD-CCCC-BBBB-0000000001F5</string>"
		"<key>posixGID</key><integer>501</integer><key>posixUID</key><integer>501</integer>"
		"<key>type</key><integer>0</integer><key>version</key><string>2</string></dict>"
		"<key>MCMMetadataVersion</key><integer>11</integer>"
		"</dict></plist>\n", content_class, bid, uuid);
	int fd = open(mp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) { write(fd, xml, (size_t)n); close(fd); }
	if (content_class == 2) chown(mp, 501, 501);
}

typedef char *(*ip_mcm_path_fn)(uint64_t cls, const char *id, bool create, bool transient, bool *existed, uint64_t *err);

static int ip_mcm_create_or_lookup(uint64_t content_class, const char *bid, char *out_path, size_t max)
{
	static ip_mcm_path_fn fn = NULL;
	if (!fn) fn = (ip_mcm_path_fn)dlsym(RTLD_DEFAULT, "container_create_or_lookup_path_for_current_user");
	if (!fn || !bid || !bid[0]) return -1;
	bool existed = false;
	uint64_t err = 0;
	char *p = fn(content_class, bid, true, false, &existed, &err);
	if (!p) return -1;
	snprintf(out_path, max, "%s", p);
	free(p);
	return 0;
}

static void ip_ensure_data_container(const char *bid, char *out_data_dir, size_t max)
{
	/* Prefer official containermanagerd (MCM) Data container (class 2) */
	if (ip_mcm_create_or_lookup(2, bid, out_data_dir, max) == 0 && out_data_dir[0]) {
		return;
	}
	const char *base = "/private/var/local/AppData";
	/* Reuse existing Data container if MCMMetadataIdentifier matches bid */
	DIR *d = opendir(base);
	if (d) {
		struct dirent *de;
		while ((de = readdir(d)) != NULL) {
			if (de->d_name[0] == 0x2e) continue;
			char mp[1024];
			snprintf(mp, sizeof(mp), "%s/%s/.com.apple.mobile_container_manager.metadata.plist", base, de->d_name);
			int fd = open(mp, O_RDONLY);
			if (fd < 0) continue;
			struct stat st;
			if (fstat(fd, &st) == 0 && st.st_size > 0 && st.st_size < 32768) {
				uint8_t *buf = malloc((size_t)st.st_size);
				if (buf && read(fd, buf, (size_t)st.st_size) == st.st_size) {
					CFDataRef dr = CFDataCreateWithBytesNoCopy(NULL, buf, st.st_size, kCFAllocatorNull);
					CFPropertyListRef pl = dr ? CFPropertyListCreateWithData(NULL, dr, kCFPropertyListImmutable, NULL, NULL) : NULL;
					if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
						char found_bid[256] = {0};
						cf_get_str((CFDictionaryRef)pl, CFSTR("MCMMetadataIdentifier"), found_bid, sizeof(found_bid));
						if (strcmp(found_bid, bid) == 0) {
							snprintf(out_data_dir, max, "%s/%s", base, de->d_name);
							CFRelease(pl); CFRelease(dr); free(buf); close(fd); closedir(d);
							return;
						}
					}
					if (pl) CFRelease(pl);
					if (dr) CFRelease(dr);
				}
				free(buf);
			}
			close(fd);
		}
		closedir(d);
	}
	char uuid[40];
	ip_gen_uuid_str(uuid);
	snprintf(out_data_dir, max, "%s/%s", base, uuid);
	ip_mkdirs(out_data_dir);
	const char *subs[5] = { "Documents", "Library", "Library/Caches", "Library/Preferences", "tmp" };
	for (int i = 0; i < 5; i++) {
		char sp[1024];
		snprintf(sp, sizeof(sp), "%s/%s", out_data_dir, subs[i]);
		ip_mkdirs(sp);
		chown(sp, 501, 501);
	}
	chown(out_data_dir, 501, 501);
	ip_write_mcm_meta(out_data_dir, bid, uuid, 2);
}

static int ip_register_with_lsd(const char *app_dir, const char *bundle_cont_dir, const char *bid)
{
	static int loaded = 0;
	if (!loaded) {
		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
		dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_LAZY);
		loaded = 1;
	}
	Class cls = objc_getClass("LSApplicationWorkspace");
	if (!cls) return -1;
	id ws = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("defaultWorkspace"));
	if (!ws) return -1;

	/* Ensure Bundle container metadata + real mobile Data container exist */
	const char *buuid = strrchr(bundle_cont_dir, 0x2f);
	if (buuid && buuid[1]) ip_write_mcm_meta(bundle_cont_dir, bid, buuid + 1, 1);
	char data_cont[512] = {0};
	ip_ensure_data_container(bid, data_cont, sizeof(data_cont));

	CFStringRef cf_bid  = CFStringCreateWithCString(NULL, bid, kCFStringEncodingUTF8);
	CFStringRef cf_path = CFStringCreateWithCString(NULL, app_dir, kCFStringEncodingUTF8);
	CFStringRef cf_cont = CFStringCreateWithCString(NULL, data_cont, kCFStringEncodingUTF8);
	const void *keys[8] = {
		CFSTR("ApplicationType"), CFSTR("CFBundleIdentifier"), CFSTR("CodeInfoIdentifier"),
		CFSTR("Path"), CFSTR("Container"), CFSTR("IsContainerized"),
		CFSTR("SignerIdentity"), CFSTR("IsDeletable")
	};
	const void *vals[8] = {
		CFSTR("User"), cf_bid, cf_bid, cf_path, cf_cont, kCFBooleanTrue,
		CFSTR("Apple iPhone OS Application Signing"), kCFBooleanTrue
	};
	CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, vals, 8,
		&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);

	BOOL ok = 0;
	SEL sel27 = sel_registerName("registerContainerizedApplicationWithInfoDictionaries:operationUUID:requestContext:saveObserver:registrationError:");
	Class uuid_cls = objc_getClass("NSUUID");
	if (uuid_cls && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(ws, sel_registerName("respondsToSelector:"), sel27)) {
		const void *arr_vals[1] = { dict };
		CFArrayRef arr = CFArrayCreate(NULL, arr_vals, 1, &kCFTypeArrayCallBacks);
		id op_uuid = ((id (*)(id, SEL))objc_msgSend)((id)uuid_cls, sel_registerName("UUID"));
		id reg_err = nil;
		((void (*)(id, SEL, CFArrayRef, id, id, id, id *))objc_msgSend)(ws, sel27, arr, op_uuid, nil, nil, &reg_err);
		ok = (reg_err == nil);
		CFRelease(arr);
	} else {
		SEL sel = sel_registerName("registerApplicationDictionary:");
		ok = ((BOOL (*)(id, SEL, CFDictionaryRef))objc_msgSend)(ws, sel, dict);
	}

	CFRelease(dict);
	CFRelease(cf_bid); CFRelease(cf_path); CFRelease(cf_cont);
	return ok ? 0 : -1;
}

static void ip_register_all_user_apps(void)
{
	ip_refresh_apps_force(1);
	pthread_mutex_lock(&g_apps_lock);
	for (int i = 0; i < g_app_count; i++) {
		if (strcmp(g_apps[i].app_type, "User") == 0) {
			char ph[512];
			snprintf(ph, sizeof(ph), "%s/PlaceholderEntitlements.plist", g_apps[i].path);
			if (access(ph, F_OK) == 0) continue;
			char cont[384];
			strncpy(cont, g_apps[i].path, sizeof(cont) - 1);
			cont[sizeof(cont) - 1] = 0;
			char *sl = strrchr(cont, 0x2f);
			if (sl) *sl = 0;
			ip_register_with_lsd(g_apps[i].path, cont, g_apps[i].bid);
		}
	}
	pthread_mutex_unlock(&g_apps_lock);
}

static void ip_handle_install(int fd, const char *req, size_t len)
{
	char pkg[512] = {0};
	CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, (const uint8_t *)req, (CFIndex)len, kCFAllocatorNull);
	CFPropertyListRef pl = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
	if (data) CFRelease(data);
	if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
		cf_get_str((CFDictionaryRef)pl, CFSTR("PackagePath"), pkg, sizeof(pkg));
	}
	if (pl) CFRelease(pl);

	char full_ipa[1024];
	const char *rel = pkg;
	while (*rel == '/') rel++;
	snprintf(full_ipa, sizeof(full_ipa), "/private/var/mobile/Media/%s", rel);

	mux_trace_log("IP_INSTALL", full_ipa, strlen(full_ipa));
	ip_send_progress(fd, "CreatingStagingDirectory", 10);
	ip_send_progress(fd, "ExtractingPackage", 35);

	char uuid[40], dst_dir[256], app_dir[512];
	memset(app_dir, 0, sizeof(app_dir));
	ip_gen_uuid_str(uuid);
	snprintf(dst_dir, sizeof(dst_dir), "/private/var/local/Apps/_staging_%s", uuid);

	if (ip_extract_ipa(full_ipa, dst_dir, app_dir, sizeof(app_dir), fd) == 0) {
		ip_send_progress(fd, "InstallingApplication", 80);
		ip_rm_rf(full_ipa);
		/* Read CFBundleIdentifier from extracted Info.plist and move into official MCM Bundle container */
		char bid[256] = {0};
		char info_p[640];
		snprintf(info_p, sizeof(info_p), "%s/Info.plist", app_dir);
		int ifd = open(info_p, O_RDONLY);
		if (ifd >= 0) {
			struct stat ist;
			if (fstat(ifd, &ist) == 0 && ist.st_size > 0 && ist.st_size < 1048576) {
				uint8_t *ibuf = malloc((size_t)ist.st_size);
				if (ibuf && read(ifd, ibuf, (size_t)ist.st_size) == ist.st_size) {
					CFDataRef idr = CFDataCreateWithBytesNoCopy(NULL, ibuf, ist.st_size, kCFAllocatorNull);
					CFPropertyListRef ipl = idr ? CFPropertyListCreateWithData(NULL, idr, kCFPropertyListImmutable, NULL, NULL) : NULL;
					if (ipl && CFGetTypeID(ipl) == CFDictionaryGetTypeID()) {
						cf_get_str((CFDictionaryRef)ipl, CFSTR("CFBundleIdentifier"), bid, sizeof(bid));
					}
					if (ipl) CFRelease(ipl);
					if (idr) CFRelease(idr);
				}
				free(ibuf);
			}
			close(ifd);
		}
		char mcm_bundle[512] = {0};
		const char *app_base = strrchr(app_dir, 0x2f);
		if (bid[0] && app_base && app_base[1] &&
		    ip_mcm_create_or_lookup(1, bid, mcm_bundle, sizeof(mcm_bundle)) == 0 && mcm_bundle[0]) {
			char final_app[640];
			snprintf(final_app, sizeof(final_app), "%s/%s", mcm_bundle, app_base + 1);
			ip_rm_rf(final_app);
			if (rename(app_dir, final_app) == 0) {
				ip_rm_rf(dst_dir);
				snprintf(app_dir, sizeof(app_dir), "%s", final_app);
				snprintf(dst_dir, sizeof(dst_dir), "%s", mcm_bundle);
			}
		} else {
			/* Fallback: rename staging dir to normal UUID dir under /private/var/local/Apps */
			char fallback_dir[256];
			snprintf(fallback_dir, sizeof(fallback_dir), "/private/var/local/Apps/%s", uuid);
			if (rename(dst_dir, fallback_dir) == 0) {
				snprintf(dst_dir, sizeof(dst_dir), "%s", fallback_dir);
			}
		}
		ip_register_all_user_apps();
		const char *done =
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
			"<key>PercentComplete</key><integer>100</integer>"
			"<key>Status</key><string>Complete</string></dict></plist>\n";
		ip_send_plist(fd, done);
	} else {
		const char *err =
			"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
			"<key>Error</key><string>PackageInspectionFailed</string>"
			"<key>ErrorDescription</key><string>Failed to extract IPA</string></dict></plist>\n";
		ip_send_plist(fd, err);
	}
}

static void ip_handle_uninstall(int fd, const char *req, size_t len)
{
	char bid[160] = {0};
	CFDataRef data = CFDataCreateWithBytesNoCopy(kCFAllocatorDefault, (const uint8_t *)req, (CFIndex)len, kCFAllocatorNull);
	CFPropertyListRef pl = data ? CFPropertyListCreateWithData(kCFAllocatorDefault, data, kCFPropertyListImmutable, NULL, NULL) : NULL;
	if (data) CFRelease(data);
	if (pl && CFGetTypeID(pl) == CFDictionaryGetTypeID()) {
		cf_get_str((CFDictionaryRef)pl, CFSTR("ApplicationIdentifier"), bid, sizeof(bid));
	}
	if (pl) CFRelease(pl);

	char app_path[384] = {0};
	if (bid[0] && ip_find_app_path(bid, app_path, sizeof(app_path)) &&
	    (strncmp(app_path, "/private/var/containers/Bundle/Application/", 43) == 0 ||
	     strncmp(app_path, "/private/var/local/Apps/", 24) == 0)) {
		char *sl = strrchr(app_path, 0x2f);
		if (sl) *sl = 0;
		ip_rm_rf(app_path);
		Class cls = objc_getClass("LSApplicationWorkspace");
		Class ucls = objc_getClass("NSUUID");
		if (cls && ucls) {
			id ws = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("defaultWorkspace"));
			SEL usel = sel_registerName("unregisterContainerizedApplicationWithBundleIdentifier:operationUUID:unregistrationOperation:precondition:requestContext:saveObserver:unregistrationError:");
			if (ws && ((BOOL (*)(id, SEL, SEL))objc_msgSend)(ws, sel_registerName("respondsToSelector:"), usel)) {
				CFStringRef cf_bid = CFStringCreateWithCString(NULL, bid, kCFStringEncodingUTF8);
				id op_uuid = ((id (*)(id, SEL))objc_msgSend)((id)ucls, sel_registerName("UUID"));
				id uerr = nil;
				((void (*)(id, SEL, CFStringRef, id, unsigned long, id, id, id, id *))objc_msgSend)(ws, usel, cf_bid, op_uuid, 0, nil, nil, nil, &uerr);
				CFRelease(cf_bid);
			}
		}
		ip_refresh_apps_force(1);
	}
	const char *done =
		"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
		"<key>PercentComplete</key><integer>100</integer>"
		"<key>Status</key><string>Complete</string></dict></plist>\n";
	ip_send_plist(fd, done);
}

static void *instproxy_worker(void *arg)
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
		mux_trace_log("IP_REQ", req, len > 64 ? 64 : len);
		if (memmem(req, len, "Browse", 6) != NULL) {
			int want_user = (memmem(req, len, "<string>User</string>", 21) != NULL);
			ip_send_browse(fd, want_user);
			const char *done =
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>Status</key><string>Complete</string></dict></plist>\n";
			if (ip_send_plist(fd, done) < 0) break;
		} else if (memmem(req, len, "Lookup", 6) != NULL) {
			ip_send_lookup(fd);
		} else if (memmem(req, len, "Uninstall", 9) != NULL) {
			ip_handle_uninstall(fd, req, len);
		} else if (memmem(req, len, "Install", 7) != NULL || memmem(req, len, "Upgrade", 7) != NULL) {
			ip_handle_install(fd, req, len);
		} else {
			const char *err =
				"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
				"<key>Error</key><string>APIInternalError</string></dict></plist>\n";
			if (ip_send_plist(fd, err) < 0) break;
		}
	}
out:
	close(fd);
	return NULL;
}

static int start_builtin_instproxy_pair(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
	int *arg = malloc(sizeof(int));
	if (!arg) { close(sv[0]); close(sv[1]); return -1; }
	*arg = sv[1];
	pthread_t th;
	if (pthread_create(&th, NULL, instproxy_worker, arg) == 0) {
		pthread_detach(th);
		return sv[0];
	}
	free(arg);
	close(sv[0]);
	close(sv[1]);
	return -1;
}
