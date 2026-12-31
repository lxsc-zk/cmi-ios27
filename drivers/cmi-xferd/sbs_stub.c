/* Built-in com.apple.springboardservices (port 62082) returning real app PNG icons */

static size_t sbs_b64_encode(const uint8_t *in, size_t len, char *out)
{
	static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t o = 0;
	for (size_t i = 0; i < len; i += 3) {
		uint32_t v = ((uint32_t)in[i]) << 16;
		if (i + 1 < len) v |= ((uint32_t)in[i + 1]) << 8;
		if (i + 2 < len) v |= (uint32_t)in[i + 2];
		out[o++] = tbl[(v >> 18) & 63];
		out[o++] = tbl[(v >> 12) & 63];
		out[o++] = (i + 1 < len) ? tbl[(v >> 6) & 63] : '=';
		out[o++] = (i + 2 < len) ? tbl[v & 63] : '=';
	}
	out[o] = 0;
	return o;
}

static int sbs_find_png(const char *app_path, char *out_png, size_t max)
{
	DIR *d = opendir(app_path);
	if (!d) return 0;
	struct dirent *de;
	char best[512] = {0};
	while ((de = readdir(d)) != NULL) {
		size_t nl = strlen(de->d_name);
		if (nl < 5 || strcasecmp(de->d_name + nl - 4, ".png") != 0) continue;
		if (strstr(de->d_name, "AppIcon60x60") || strstr(de->d_name, "AppIcon")) {
			snprintf(out_png, max, "%s/%s", app_path, de->d_name);
			closedir(d);
			return 1;
		}
		if (!best[0] && (strstr(de->d_name, "Icon") || strstr(de->d_name, "icon"))) {
			snprintf(best, sizeof(best), "%s/%s", app_path, de->d_name);
		}
	}
	closedir(d);
	if (best[0]) {
		strncpy(out_png, best, max - 1);
		out_png[max - 1] = 0;
		return 1;
	}
	return 0;
}

static void *sbs_worker(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	char req[16384];
	static const char *fallback_png_b64 = "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mNk+M9QDwADhgGAWjR9awAAAABJRU5ErkJggg==";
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

		if (memmem(req, len, "getIconState", 12)) {
			const char *resp = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><array></array></plist>\n";
			if (ip_send_plist(fd, resp) < 0) break;
		} else if (memmem(req, len, "getIconPNGData", 14)) {
			char bid[160] = {0}, app_path[384] = {0}, png_path[512] = {0};
			char *k = strstr(req, "<key>bundleId</key>");
			if (k) {
				char *s = strstr(k, "<string>");
				if (s) {
					s += 8;
					char *e = strstr(s, "</string>");
					if (e && (size_t)(e - s) < sizeof(bid)) {
						memcpy(bid, s, (size_t)(e - s));
						bid[e - s] = 0;
					}
				}
			}
			int sent = 0;
			if (bid[0] && ip_find_app_path(bid, app_path, sizeof(app_path)) &&
			    sbs_find_png(app_path, png_path, sizeof(png_path))) {
				int pfd = open(png_path, O_RDONLY);
				if (pfd >= 0) {
					struct stat st;
					if (fstat(pfd, &st) == 0 && st.st_size > 0 && st.st_size <= 256 * 1024) {
						uint8_t *raw = malloc((size_t)st.st_size);
						char *b64 = malloc(((size_t)st.st_size * 4) / 3 + 16);
						char *resp = malloc(((size_t)st.st_size * 4) / 3 + 512);
						if (raw && b64 && resp && read(pfd, raw, (size_t)st.st_size) == st.st_size) {
							sbs_b64_encode(raw, (size_t)st.st_size, b64);
							snprintf(resp, ((size_t)st.st_size * 4) / 3 + 512,
								"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
								"<key>pngData</key><data>%s</data></dict></plist>\n", b64);
							ip_send_plist(fd, resp);
							sent = 1;
						}
						free(raw); free(b64); free(resp);
					}
					close(pfd);
				}
			}
			if (!sent) {
				char resp[512];
				snprintf(resp, sizeof(resp),
					"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
					"<key>pngData</key><data>%s</data></dict></plist>\n", fallback_png_b64);
				if (ip_send_plist(fd, resp) < 0) break;
			}
		} else if (memmem(req, len, "Wallpaper", 9)) {
			CFDataRef png = capture_screen_png();
			if (png) {
				size_t plen = (size_t)CFDataGetLength(png);
				char *b64 = malloc((plen * 4) / 3 + 16);
				char *resp = malloc((plen * 4) / 3 + 512);
				if (b64 && resp) {
					sbs_b64_encode(CFDataGetBytePtr(png), plen, b64);
					snprintf(resp, (plen * 4) / 3 + 512,
						"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
						"<key>pngData</key><data>%s</data></dict></plist>\n", b64);
					ip_send_plist(fd, resp);
				}
				free(b64); free(resp);
				CFRelease(png);
			} else {
				const char *resp = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict></dict></plist>\n";
				if (ip_send_plist(fd, resp) < 0) break;
			}
		} else {
			const char *resp = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict></dict></plist>\n";
			if (ip_send_plist(fd, resp) < 0) break;
		}
	}
out:
	close(fd);
	return NULL;
}

static int start_builtin_sbs_pair(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
	int *arg = malloc(sizeof(int));
	if (!arg) { close(sv[0]); close(sv[1]); return -1; }
	*arg = sv[1];
	pthread_t th;
	if (pthread_create(&th, NULL, sbs_worker, arg) == 0) {
		pthread_detach(th);
		return sv[0];
	}
	free(arg);
	close(sv[0]);
	close(sv[1]);
	return -1;
}
