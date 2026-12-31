#include <dirent.h>
#include <sys/stat.h>

static void *mux_main_thread(void *arg);

static ssize_t read_line(int fd, char *buf, size_t max)
{
	size_t n = 0;
	while (n + 1 < max) {
		char c;
		ssize_t r = read(fd, &c, 1);
		if (r <= 0) return n ? (ssize_t)n : -1;
		if (c == '\r') continue;
		if (c == '\n') break;
		buf[n++] = c;
	}
	buf[n] = 0;
	return (ssize_t)n;
}

static void send_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	while (len > 0) {
		ssize_t w = write(fd, p, len);
		if (w <= 0) break;
		p += w;
		len -= (size_t)w;
	}
}

static void handle_xfer_client(int cfd)
{
	char line[1024];
	if (read_line(cfd, line, sizeof(line)) < 0) {
		close(cfd);
		return;
	}
	if (strcmp(line, "PING") == 0) {
		send_all(cfd, "PONG\n", 5);
	} else if (strncmp(line, "LIST ", 5) == 0) {
		DIR *d = opendir(line + 5);
		if (!d) {
			char err[64];
			snprintf(err, sizeof(err), "ERR %d\n", errno);
			send_all(cfd, err, strlen(err));
		} else {
			send_all(cfd, "OK\n", 3);
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
				char row[512];
				char kind = (de->d_type == DT_DIR) ? 'D' : 'F';
				snprintf(row, sizeof(row), "%c %s\n", kind, de->d_name);
				send_all(cfd, row, strlen(row));
			}
			closedir(d);
		}
	} else if (strncmp(line, "GET ", 4) == 0) {
		int f = open(line + 4, O_RDONLY);
		if (f < 0) {
			char err[64];
			snprintf(err, sizeof(err), "ERR %d\n", errno);
			send_all(cfd, err, strlen(err));
		} else {
			struct stat st;
			fstat(f, &st);
			char hdr[64];
			snprintf(hdr, sizeof(hdr), "OK %lld\n", (long long)st.st_size);
			send_all(cfd, hdr, strlen(hdr));
			uint8_t buf[16384];
			ssize_t r;
			while ((r = read(f, buf, sizeof(buf))) > 0)
				send_all(cfd, buf, (size_t)r);
			close(f);
		}
	} else if (strncmp(line, "PUT ", 4) == 0) {
		char *sp = strrchr(line + 4, ' ');
		if (!sp) {
			send_all(cfd, "ERR bad_put\n", 12);
		} else {
			*sp = 0;
			const char *path = line + 4;
			long long total = atoll(sp + 1);
			int f = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
			if (f < 0) {
				char err[64];
				snprintf(err, sizeof(err), "ERR %d\n", errno);
				send_all(cfd, err, strlen(err));
			} else {
				uint8_t buf[16384];
				long long left = total;
				while (left > 0) {
					size_t want = left > (long long)sizeof(buf) ? sizeof(buf) : (size_t)left;
					ssize_t r = read(cfd, buf, want);
					if (r <= 0) break;
					ssize_t w = write(f, buf, (size_t)r);
					(void)w;
					left -= r;
				}
				fsync(f);
				close(f);
				if (left == 0) send_all(cfd, "OK\n", 3);
				else send_all(cfd, "ERR short\n", 10);
			}
		}
	} else if (strncmp(line, "RESTART", 7) == 0) {
		send_all(cfd, "OK\n", 3);
		close(cfd);
		_exit(0);
	} else {
		send_all(cfd, "ERR unknown\n", 12);
	}
	close(cfd);
}

int main(void)
{
	pthread_t mth;
	if (pthread_create(&mth, NULL, mux_main_thread, NULL) == 0)
		pthread_detach(mth);

	int sfd = socket(AF_INET, SOCK_STREAM, 0);
	int one = 1;
	setsockopt(sfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	struct sockaddr_in sa;
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(2222);
	sa.sin_addr.s_addr = htonl(INADDR_ANY);
	bind(sfd, (struct sockaddr *)&sa, sizeof(sa));
	listen(sfd, 16);
	for (;;) {
		int cfd = accept(sfd, NULL, NULL);
		if (cfd >= 0) handle_xfer_client(cfd);
	}
	return 0;
}
