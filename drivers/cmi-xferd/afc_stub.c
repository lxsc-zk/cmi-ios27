/* Built-in lightweight Apple AFC (port 62080) server for i4Tools / libimobiledevice */
#include <dirent.h>
#include <sys/stat.h>

#define AFC_MAGIC "CFA6LPAA"
#define AFC_OP_STATUS          0x01
#define AFC_OP_DATA            0x02
#define AFC_OP_READ_DIR        0x03
#define AFC_OP_REMOVE_PATH     0x08
#define AFC_OP_MAKE_DIR        0x09
#define AFC_OP_GET_FILE_INFO   0x0a
#define AFC_OP_GET_DEVINFO     0x0b
#define AFC_OP_FILE_OPEN       0x0d
#define AFC_OP_FILE_OPEN_RES   0x0e
#define AFC_OP_READ            0x0f
#define AFC_OP_WRITE           0x10
#define AFC_OP_FILE_CLOSE      0x14
#define AFC_OP_FILE_SEEK       0x11
#define AFC_OP_FILE_TELL       0x12
#define AFC_OP_FILE_TRUNCATE   0x15
#define AFC_OP_RENAME_PATH     0x18
#define AFC_OP_REMOVE_RECURS   0x22

#define AFC_E_SUCCESS          0
#define AFC_E_UNKNOWN_HEADER   1
#define AFC_E_OBJECT_NOT_FOUND 8
#define AFC_E_INVALID_ARG      7
#define AFC_E_OP_NOT_SUPPORTED 11

struct __attribute__((packed)) afc_hdr {
	char     magic[8];
	uint64_t entire_len;
	uint64_t this_len;
	uint64_t packet_num;
	uint64_t operation;
};

static int afc_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	while (len > 0) {
		ssize_t r = read(fd, p, len);
		if (r <= 0) return -1;
		p += r;
		len -= (size_t)r;
	}
	return 0;
}

static int afc_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t w = write(fd, p, len);
		if (w <= 0) return -1;
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

static int afc_send_pkt(int fd, uint64_t pkt_num, uint64_t op, const void *data, size_t dlen)
{
	struct afc_hdr h;
	memcpy(h.magic, AFC_MAGIC, 8);
	h.entire_len = 40 + dlen;
	h.this_len   = 40 + dlen;
	h.packet_num = pkt_num;
	h.operation  = op;
	if (afc_write_all(fd, &h, 40) < 0) return -1;
	if (dlen > 0 && afc_write_all(fd, data, dlen) < 0) return -1;
	return 0;
}

static int afc_send_status(int fd, uint64_t pkt_num, uint64_t status)
{
	return afc_send_pkt(fd, pkt_num, AFC_OP_STATUS, &status, 8);
}

static void afc_resolve_path(const char *rel, char *out, size_t outsz)
{
	while (*rel == '/') rel++;
	if (!*rel)
		snprintf(out, outsz, "/private/var/mobile/Media");
	else
		snprintf(out, outsz, "/private/var/mobile/Media/%s", rel);
}

static void *afc_worker(void *arg)
{
	int fd = *(int *)arg;
	free(arg);
	int open_fds[64];
	for (int i = 0; i < 64; i++) open_fds[i] = -1;

	for (;;) {
		struct afc_hdr h;
		if (afc_read_all(fd, &h, 40) < 0) break;
		if (memcmp(h.magic, AFC_MAGIC, 8) != 0) break;
		if (h.entire_len < 40 || h.entire_len > (32u << 20)) break;
		size_t plen = (size_t)(h.entire_len - 40);
		uint8_t *body = plen ? malloc(plen + 1) : NULL;
		if (plen) {
			if (!body || afc_read_all(fd, body, plen) < 0) { free(body); break; }
			body[plen] = 0;
		}

		if (h.operation == AFC_OP_GET_DEVINFO) {
			unsigned long long tot = 64000000000ULL, avail = 32000000000ULL, bsz = 4096;
			struct statvfs st;
			if (statvfs("/private/var", &st) == 0) {
				bsz = st.f_frsize;
				tot = (unsigned long long)st.f_blocks * bsz;
				avail = (unsigned long long)st.f_bavail * bsz;
			}
			char kv[512];
			int n = 0;
			n += snprintf(kv + n, sizeof(kv) - n, "Model%c%s%c", 0, "iPhone14,4", 0);
			n += snprintf(kv + n, sizeof(kv) - n, "FSTotalBytes%c%llu%c", 0, tot, 0);
			n += snprintf(kv + n, sizeof(kv) - n, "FSFreeBytes%c%llu%c", 0, avail, 0);
			n += snprintf(kv + n, sizeof(kv) - n, "FSBlockSize%c%llu%c", 0, bsz, 0);
			afc_send_pkt(fd, h.packet_num, AFC_OP_DATA, kv, (size_t)n);
		} else if (h.operation == AFC_OP_READ_DIR) {
			char full[1024];
			afc_resolve_path(body ? (const char *)body : "", full, sizeof(full));
			DIR *d = opendir(full);
			if (!d) {
				afc_send_status(fd, h.packet_num, AFC_E_OBJECT_NOT_FOUND);
			} else {
				char out[16384];
				size_t off = 0;
				struct dirent *de;
				while ((de = readdir(d)) != NULL) {
					size_t nl = strlen(de->d_name) + 1;
					if (off + nl >= sizeof(out)) break;
					memcpy(out + off, de->d_name, nl);
					off += nl;
				}
				closedir(d);
				afc_send_pkt(fd, h.packet_num, AFC_OP_DATA, out, off);
			}
		} else if (h.operation == AFC_OP_GET_FILE_INFO) {
			char full[1024];
			afc_resolve_path(body ? (const char *)body : "", full, sizeof(full));
			struct stat st;
			if (lstat(full, &st) < 0) {
				afc_send_status(fd, h.packet_num, AFC_E_OBJECT_NOT_FOUND);
			} else {
				const char *ifmt = S_ISDIR(st.st_mode) ? "S_IFDIR" : S_ISLNK(st.st_mode) ? "S_IFLNK" : "S_IFREG";
				char kv[512];
				int n = 0;
				n += snprintf(kv + n, sizeof(kv) - n, "st_size%c%lld%c", 0, (long long)st.st_size, 0);
				n += snprintf(kv + n, sizeof(kv) - n, "st_blocks%c%lld%c", 0, (long long)st.st_blocks, 0);
				n += snprintf(kv + n, sizeof(kv) - n, "st_nlink%c%u%c", 0, (unsigned)st.st_nlink, 0);
				n += snprintf(kv + n, sizeof(kv) - n, "st_ifmt%c%s%c", 0, ifmt, 0);
				n += snprintf(kv + n, sizeof(kv) - n, "st_mtime%c%lld000000000%c", 0, (long long)st.st_mtime, 0);
				n += snprintf(kv + n, sizeof(kv) - n, "st_birthtime%c%lld000000000%c", 0, (long long)st.st_ctime, 0);
				afc_send_pkt(fd, h.packet_num, AFC_OP_DATA, kv, (size_t)n);
			}
		} else if (h.operation == AFC_OP_MAKE_DIR) {
			char full[1024];
			afc_resolve_path(body ? (const char *)body : "", full, sizeof(full));
			afc_send_status(fd, h.packet_num, (mkdir(full, 0755) == 0 || errno == EEXIST) ? AFC_E_SUCCESS : AFC_E_INVALID_ARG);
		} else if (h.operation == AFC_OP_REMOVE_PATH) {
			char full[1024];
			afc_resolve_path(body ? (const char *)body : "", full, sizeof(full));
			int rc = unlink(full);
			if (rc < 0) rc = rmdir(full);
			afc_send_status(fd, h.packet_num, rc == 0 ? AFC_E_SUCCESS : AFC_E_OBJECT_NOT_FOUND);
		} else if (h.operation == AFC_OP_FILE_OPEN && plen >= 9) {
			uint64_t mode;
			memcpy(&mode, body, 8);
			char full[1024];
			afc_resolve_path((const char *)(body + 8), full, sizeof(full));
			int flags = O_RDONLY;
			if (mode == 2) flags = O_RDWR;
			else if (mode == 3) flags = O_WRONLY | O_CREAT | O_TRUNC;
			else if (mode == 4) flags = O_RDWR | O_CREAT | O_TRUNC;
			else if (mode == 5) flags = O_WRONLY | O_CREAT | O_APPEND;
			else if (mode == 6) flags = O_RDWR | O_CREAT | O_APPEND;
			if (flags & O_CREAT) {
				char *sl = strrchr(full, '/');
				if (sl && sl != full) {
					*sl = 0;
					for (char *p = full + 1; *p; p++) { if (*p == '/') { *p = 0; mkdir(full, 0755); *p = '/'; } }
					mkdir(full, 0755);
					*sl = '/';
				}
			}
			int f = open(full, flags, 0644);
			if (f < 0) {
				afc_send_status(fd, h.packet_num, AFC_E_OBJECT_NOT_FOUND);
			} else {
				int slot = -1;
				for (int i = 1; i < 64; i++) if (open_fds[i] < 0) { slot = i; break; }
				if (slot < 0) { close(f); afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG); }
				else {
					open_fds[slot] = f;
					uint64_t hnd = (uint64_t)slot;
					afc_send_pkt(fd, h.packet_num, AFC_OP_FILE_OPEN_RES, &hnd, 8);
				}
			}
		} else if (h.operation == AFC_OP_READ && plen >= 16) {
			uint64_t hnd, want;
			memcpy(&hnd, body, 8);
			memcpy(&want, body + 8, 8);
			if (hnd < 64 && open_fds[hnd] >= 0) {
				if (want > 65536) want = 65536;
				uint8_t *rbuf = malloc((size_t)want);
				ssize_t r = rbuf ? read(open_fds[hnd], rbuf, (size_t)want) : -1;
				if (r >= 0) afc_send_pkt(fd, h.packet_num, AFC_OP_DATA, rbuf, (size_t)r);
				else afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
				free(rbuf);
			} else {
				afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
			}
		} else if (h.operation == AFC_OP_WRITE && plen >= 8) {
			uint64_t hnd;
			memcpy(&hnd, body, 8);
			if (hnd < 64 && open_fds[hnd] >= 0) {
				size_t woff = 0, wrem = plen - 8;
				ssize_t w = 0;
				while (woff < wrem) {
					w = write(open_fds[hnd], body + 8 + woff, wrem - woff);
					if (w <= 0) break;
					woff += (size_t)w;
				}
				afc_send_status(fd, h.packet_num, w >= 0 ? AFC_E_SUCCESS : AFC_E_INVALID_ARG);
			} else {
				afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
			}
		} else if (h.operation == AFC_OP_FILE_SEEK && plen >= 24) {
			uint64_t hnd, whence; int64_t off;
			memcpy(&hnd, body, 8); memcpy(&whence, body + 8, 8); memcpy(&off, body + 16, 8);
			int wh = (whence == 0) ? SEEK_SET : (whence == 1) ? SEEK_CUR : SEEK_END;
			if (hnd < 64 && open_fds[hnd] >= 0 && lseek(open_fds[hnd], (off_t)off, wh) >= 0)
				afc_send_status(fd, h.packet_num, AFC_E_SUCCESS);
			else afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
		} else if (h.operation == AFC_OP_FILE_TELL && plen >= 8) {
			uint64_t hnd; memcpy(&hnd, body, 8);
			off_t pos = (hnd < 64 && open_fds[hnd] >= 0) ? lseek(open_fds[hnd], 0, SEEK_CUR) : -1;
			if (pos >= 0) { uint64_t u = (uint64_t)pos; afc_send_pkt(fd, h.packet_num, AFC_OP_DATA, &u, 8); }
			else afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
		} else if (h.operation == AFC_OP_FILE_TRUNCATE && plen >= 16) {
			uint64_t hnd, nsz; memcpy(&hnd, body, 8); memcpy(&nsz, body + 8, 8);
			if (hnd < 64 && open_fds[hnd] >= 0 && ftruncate(open_fds[hnd], (off_t)nsz) == 0)
				afc_send_status(fd, h.packet_num, AFC_E_SUCCESS);
			else afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
		} else if (h.operation == AFC_OP_RENAME_PATH && plen >= 2) {
			const char *p1 = (const char *)body;
			size_t l1 = strnlen(p1, plen);
			if (l1 + 1 < plen) {
				char f1[1024], f2[1024];
				afc_resolve_path(p1, f1, sizeof(f1));
				afc_resolve_path(p1 + l1 + 1, f2, sizeof(f2));
				afc_send_status(fd, h.packet_num, rename(f1, f2) == 0 ? AFC_E_SUCCESS : AFC_E_INVALID_ARG);
			} else afc_send_status(fd, h.packet_num, AFC_E_INVALID_ARG);
		} else if (h.operation == AFC_OP_REMOVE_RECURS && plen >= 1) {
			char full[1024];
			afc_resolve_path((const char *)body, full, sizeof(full));
			/* Simple unlink/rmdir; deep staging dirs cleaned by instproxy */
			int rc = unlink(full);
			if (rc < 0) rc = rmdir(full);
			afc_send_status(fd, h.packet_num, rc == 0 ? AFC_E_SUCCESS : AFC_E_SUCCESS);
		} else if (h.operation == AFC_OP_FILE_CLOSE && plen >= 8) {
			uint64_t hnd;
			memcpy(&hnd, body, 8);
			if (hnd < 64 && open_fds[hnd] >= 0) {
				close(open_fds[hnd]);
				open_fds[hnd] = -1;
			}
			afc_send_status(fd, h.packet_num, AFC_E_SUCCESS);
		} else {
			afc_send_status(fd, h.packet_num, AFC_E_OP_NOT_SUPPORTED);
		}
		free(body);
	}
	for (int i = 0; i < 64; i++) if (open_fds[i] >= 0) close(open_fds[i]);
	close(fd);
	return NULL;
}

static int start_builtin_afc_pair(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv) < 0) return -1;
	{ int bsz = 512 * 1024; setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bsz, sizeof(bsz)); setsockopt(sv[0], SOL_SOCKET, SO_RCVBUF, &bsz, sizeof(bsz)); setsockopt(sv[1], SOL_SOCKET, SO_SNDBUF, &bsz, sizeof(bsz)); setsockopt(sv[1], SOL_SOCKET, SO_RCVBUF, &bsz, sizeof(bsz)); }
	int *arg = malloc(sizeof(int));
	if (!arg) { close(sv[0]); close(sv[1]); return -1; }
	*arg = sv[1];
	pthread_t th;
	if (pthread_create(&th, NULL, afc_worker, arg) == 0) {
		pthread_detach(th);
		return sv[0];
	}
	free(arg);
	close(sv[0]);
	close(sv[1]);
	return -1;
}
