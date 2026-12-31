/* Built-in Apple com.apple.mobile.screenshotr (port 62083) via CARenderServerRenderDisplay + ImageIO */
#include <CoreGraphics/CoreGraphics.h>
#include <ImageIO/ImageIO.h>

static CFDataRef capture_screen_png(void)
{
	static void *ios = NULL;
	static void *(*fn_lookup)(uint32_t) = NULL;
	static int (*fn_surf_lock)(void *, uint32_t, uint32_t *) = NULL;
	static int (*fn_surf_unlock)(void *, uint32_t, uint32_t *) = NULL;
	static void *(*fn_surf_base)(void *) = NULL;
	static size_t (*fn_surf_w)(void *) = NULL;
	static size_t (*fn_surf_h)(void *) = NULL;
	static size_t (*fn_surf_bpr)(void *) = NULL;

	if (!ios) {
		ios = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
		if (ios) {
			fn_lookup      = dlsym(ios, "IOSurfaceLookup");
			fn_surf_lock   = dlsym(ios, "IOSurfaceLock");
			fn_surf_unlock = dlsym(ios, "IOSurfaceUnlock");
			fn_surf_base   = dlsym(ios, "IOSurfaceGetBaseAddress");
			fn_surf_w      = dlsym(ios, "IOSurfaceGetWidth");
			fn_surf_h      = dlsym(ios, "IOSurfaceGetHeight");
			fn_surf_bpr    = dlsym(ios, "IOSurfaceGetBytesPerRow");
		}
	}
	if (!fn_lookup || !fn_surf_lock || !fn_surf_base) return NULL;

	void *surf = NULL;
	uint32_t found_sid = 0;
	for (uint32_t sid = 2; sid <= 80; sid++) {
		void *cand = fn_lookup(sid);
		if (!cand) continue;
		size_t cw = fn_surf_w(cand), ch = fn_surf_h(cand);
		if (cw == 1080 && ch == 2340) {
			fn_surf_lock(cand, 1, NULL);
			uint8_t *p = (uint8_t *)fn_surf_base(cand);
			size_t bpr = fn_surf_bpr(cand);
			uint64_t nz = 0;
			if (p) {
				for (size_t y = 0; y < ch && !nz; y += 64)
					for (size_t x = 0; x < cw && !nz; x += 64)
						nz |= p[y*bpr + x*4] | p[y*bpr + x*4 + 1] | p[y*bpr + x*4 + 2];
			}
			fn_surf_unlock(cand, 1, NULL);
			if (nz) {
				surf = cand;
				found_sid = sid;
				break;
			}
		}
		CFRelease(cand);
	}
	char msg[128];
	snprintf(msg, sizeof(msg), "found_sid=%u surf=%p", found_sid, surf);
	mux_trace_log("SCR_SID", msg, strlen(msg));
	if (!surf) return NULL;

	fn_surf_lock(surf, 1, NULL);
	void *base = fn_surf_base(surf);
	size_t w = fn_surf_w(surf), h = fn_surf_h(surf), stride = fn_surf_bpr(surf);

	CFMutableDataRef png = CFDataCreateMutable(NULL, 0);
	CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
	CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, base, stride * h, NULL);
	CGImageRef img = CGImageCreate(w, h, 8, 32, stride, cs,
		kCGBitmapByteOrder32Little | kCGImageAlphaNoneSkipFirst,
		prov, NULL, false, kCGRenderingIntentDefault);
	if (img && png) {
		CGImageDestinationRef dst = CGImageDestinationCreateWithData(png, CFSTR("public.png"), 1, NULL);
		if (dst) {
			CGImageDestinationAddImage(dst, img, NULL);
			CGImageDestinationFinalize(dst);
			CFRelease(dst);
		}
	}
	if (img) CGImageRelease(img);
	if (prov) CGDataProviderRelease(prov);
	if (cs) CGColorSpaceRelease(cs);
	fn_surf_unlock(surf, 1, NULL);
	CFRelease(surf);
	return png;
}

static int scr_send_cfplist(int fd, CFPropertyListRef pl)
{
	CFDataRef data = CFPropertyListCreateData(NULL, pl, kCFPropertyListBinaryFormat_v1_0, 0, NULL);
	if (!data) return -1;
	uint32_t len = (uint32_t)CFDataGetLength(data);
	uint32_t nlen = htonl(len);
	const uint8_t *p = CFDataGetBytePtr(data);
	int rc = 0;
	if (write(fd, &nlen, 4) != 4) rc = -1;
	size_t off = 0;
	while (rc == 0 && off < len) {
		ssize_t w = write(fd, p + off, len - off);
		if (w <= 0) { rc = -1; break; }
		off += (size_t)w;
	}
	CFRelease(data);
	return rc;
}

static void *screenshotr_worker(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	char req[16384];

	/* 1. Send DLMessageVersionExchange [300, 0] */
	int v_maj = 300, v_min = 0;
	CFNumberRef n_maj = CFNumberCreate(NULL, kCFNumberIntType, &v_maj);
	CFNumberRef n_min = CFNumberCreate(NULL, kCFNumberIntType, &v_min);
	const void *v_arr[3] = { CFSTR("DLMessageVersionExchange"), n_maj, n_min };
	CFArrayRef ver_msg = CFArrayCreate(NULL, v_arr, 3, &kCFTypeArrayCallBacks);
	CFRelease(n_maj); CFRelease(n_min);
	int rc = scr_send_cfplist(fd, ver_msg);
	CFRelease(ver_msg);
	if (rc < 0) goto out;

	/* 2. Read client DLVersionsOk */
	uint32_t nlen = 0;
	size_t got = 0;
	while (got < 4) { ssize_t r = read(fd, ((uint8_t *)&nlen) + got, 4 - got); if (r <= 0) goto out; got += (size_t)r; }
	uint32_t len = ntohl(nlen);
	if (len == 0 || len >= sizeof(req)) goto out;
	got = 0;
	while (got < len) { ssize_t r = read(fd, req + got, len - got); if (r <= 0) goto out; got += (size_t)r; }

	/* 3. Send DLMessageDeviceReady */
	const void *r_arr[1] = { CFSTR("DLMessageDeviceReady") };
	CFArrayRef rdy_msg = CFArrayCreate(NULL, r_arr, 1, &kCFTypeArrayCallBacks);
	rc = scr_send_cfplist(fd, rdy_msg);
	CFRelease(rdy_msg);
	if (rc < 0) goto out;

	/* 4. Loop for ScreenShotRequest */
	for (;;) {
		got = 0;
		while (got < 4) { ssize_t r = read(fd, ((uint8_t *)&nlen) + got, 4 - got); if (r <= 0) goto out; got += (size_t)r; }
		len = ntohl(nlen);
		if (len == 0 || len >= sizeof(req)) goto out;
		got = 0;
		while (got < len) { ssize_t r = read(fd, req + got, len - got); if (r <= 0) goto out; got += (size_t)r; }

		if (memmem(req, len, "Disconnect", 10)) break;
		if (memmem(req, len, "ScreenShotRequest", 17)) {
			CFDataRef png = capture_screen_png();
			if (!png) break;
			const void *dkeys[2] = { CFSTR("MessageType"), CFSTR("ScreenShotData") };
			const void *dvals[2] = { CFSTR("ScreenShotReply"), png };
			CFDictionaryRef dict = CFDictionaryCreate(NULL, dkeys, dvals, 2,
				&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
			const void *m_arr[2] = { CFSTR("DLMessageProcessMessage"), dict };
			CFArrayRef reply = CFArrayCreate(NULL, m_arr, 2, &kCFTypeArrayCallBacks);
			rc = scr_send_cfplist(fd, reply);
			CFRelease(reply);
			CFRelease(dict);
			CFRelease(png);
			if (rc < 0) break;
		}
	}
out:
	close(fd);
	return NULL;
}

static int start_builtin_screenshotr_pair(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
	int *arg = malloc(sizeof(int));
	if (!arg) { close(sv[0]); close(sv[1]); return -1; }
	*arg = sv[1];
	pthread_t th;
	if (pthread_create(&th, NULL, screenshotr_worker, arg) == 0) {
		pthread_detach(th);
		return sv[0];
	}
	free(arg);
	close(sv[0]);
	close(sv[1]);
	return -1;
}
