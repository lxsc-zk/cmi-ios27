#include <spawn.h>
extern char **environ;
#include <sys/time.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <poll.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>

#define MUX_PROTO_VERSION 0
#define MUX_PROTO_TCP     6
#define MUX_MAGIC         0xfeedfaceu
#define MAX_CONNS         32
#include "lockdown_stub.c"
#include "afc_stub.c"
#include "instproxy_stub.c"
#include "screenshotr_stub.c"
#include "sbs_stub.c"
#define MAX_USB_PKT       16384
#define MAX_TCP_PAYLOAD   14000

#define TH_FIN 0x01
#define TH_SYN 0x02
#define TH_RST 0x04
#define TH_PSH 0x08
#define TH_ACK 0x10

struct __attribute__((packed)) mux_hdr {
	uint32_t protocol;
	uint32_t length;
	uint32_t magic;
	uint16_t tx_seq;
	uint16_t rx_seq;
};

struct __attribute__((packed)) ver_body {
	uint32_t major;
	uint32_t minor;
	uint32_t padding;
};

struct __attribute__((packed)) tcp_hdr {
	uint16_t sport;
	uint16_t dport;
	uint32_t seq;
	uint32_t ack;
	uint8_t  off;
	uint8_t  flags;
	uint16_t win;
	uint16_t sum;
	uint16_t urp;
};

struct conn {
	int      used;
	int      fd;
	uint16_t host_port;
	uint16_t dev_port;
	uint32_t my_seq;
	uint32_t peer_seq;
};

static int g_mux_fd = -1;
static pthread_mutex_t g_tx_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_conn_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t g_tx_seq = 0;
static uint16_t g_rx_seq = 0;
static int g_v2 = 0;
static struct conn g_conns[MAX_CONNS];

static void mux_send_raw(const void *buf, size_t len)
{
	pthread_mutex_lock(&g_tx_lock);
	if (g_mux_fd >= 0) {
		ssize_t r = write(g_mux_fd, buf, len);
		(void)r;
	}
	pthread_mutex_unlock(&g_tx_lock);
}

static void mux_send_version(uint32_t major, uint32_t minor)
{
	struct { uint32_t proto; uint32_t len; struct ver_body v; } __attribute__((packed)) pkt;
	memset(&pkt, 0, sizeof(pkt));
	pkt.proto   = htonl(MUX_PROTO_VERSION);
	pkt.len     = htonl(sizeof(pkt));
	pkt.v.major = htonl(major);
	pkt.v.minor = htonl(minor);
	mux_send_raw(&pkt, sizeof(pkt));
}

static void mux_send_tcp(uint16_t dev_port, uint16_t host_port, uint32_t seq, uint32_t ack,
                         uint8_t flags, const uint8_t *data, size_t dlen)
{
	static uint8_t pkt[MAX_USB_PKT];
	size_t hlen = g_v2 ? sizeof(struct mux_hdr) : 8;
	size_t total = hlen + sizeof(struct tcp_hdr) + dlen;
	if (total > sizeof(pkt))
		return;

	pthread_mutex_lock(&g_tx_lock);
	if (g_v2) {
		struct mux_hdr *h = (struct mux_hdr *)pkt;
		h->protocol = htonl(MUX_PROTO_TCP);
		h->length   = htonl((uint32_t)total);
		h->magic    = htonl(MUX_MAGIC);
		h->tx_seq   = htons(g_tx_seq++);
		h->rx_seq   = htons(g_rx_seq);
	} else {
		uint32_t *h = (uint32_t *)pkt;
		h[0] = htonl(MUX_PROTO_TCP);
		h[1] = htonl((uint32_t)total);
	}
	struct tcp_hdr *t = (struct tcp_hdr *)(pkt + hlen);
	memset(t, 0, sizeof(*t));
	t->sport = htons(dev_port);
	t->dport = htons(host_port);
	t->seq   = htonl(seq);
	t->ack   = htonl(ack);
	t->off   = (5u << 4);
	t->flags = flags;
	t->win   = htons(48);
	if (dlen)
		memcpy(pkt + hlen + sizeof(struct tcp_hdr), data, dlen);
	if (g_mux_fd >= 0) {
		ssize_t r = write(g_mux_fd, pkt, total);
		(void)r;
	}
	pthread_mutex_unlock(&g_tx_lock);
}

static struct conn *find_conn(uint16_t host_port, uint16_t dev_port)
{
	for (int i = 0; i < MAX_CONNS; i++) {
		if (g_conns[i].used && g_conns[i].host_port == host_port && g_conns[i].dev_port == dev_port)
			return &g_conns[i];
	}
	return NULL;
}

static void close_conn_locked(struct conn *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	c->used = 0;
}

static void *conn_reader_thread(void *arg)
{
	struct conn *c = (struct conn *)arg;
	uint8_t buf[MAX_TCP_PAYLOAD];

	for (;;) {
		pthread_mutex_lock(&g_conn_lock);
		int fd = c->used ? c->fd : -1;
		pthread_mutex_unlock(&g_conn_lock);
		if (fd < 0)
			break;

		/* Avoid 512-byte multiple total USB packet length so DWC3 always ends with short packet */
		size_t max_r = sizeof(buf);
		ssize_t n = recv(fd, buf, max_r, 0);
		if (n <= 0) {
			pthread_mutex_lock(&g_conn_lock);
			if (c->used && c->fd == fd) {
				uint16_t dp = c->dev_port, hp = c->host_port;
				uint32_t ms = c->my_seq, ps = c->peer_seq;
				c->my_seq++;
				close_conn_locked(c);
				pthread_mutex_unlock(&g_conn_lock);
				mux_send_tcp(dp, hp, ms, ps, TH_FIN | TH_ACK, NULL, 0);
			} else {
				pthread_mutex_unlock(&g_conn_lock);
			}
			break;
		}
		size_t hlen = (g_v2 ? sizeof(struct mux_hdr) : 8) + sizeof(struct tcp_hdr);
		size_t off = 0;
		while (off < (size_t)n) {
			size_t chunk = (size_t)n - off;
			if (((hlen + chunk) % 512) == 0 && chunk > 1)
				chunk--;
			pthread_mutex_lock(&g_conn_lock);
			if (!c->used || c->fd != fd) {
				pthread_mutex_unlock(&g_conn_lock);
				return NULL;
			}
			uint16_t dp = c->dev_port, hp = c->host_port;
			uint32_t ms = c->my_seq, ps = c->peer_seq;
			c->my_seq += (uint32_t)chunk;
			pthread_mutex_unlock(&g_conn_lock);
			mux_send_tcp(dp, hp, ms, ps, TH_ACK, buf + off, chunk);
			off += chunk;
		}
	}
	return NULL;
}

static void handle_tcp(const uint8_t *p, size_t len)
{
	if (len < sizeof(struct tcp_hdr))
		return;
	const struct tcp_hdr *t = (const struct tcp_hdr *)p;
	uint16_t host_port = ntohs(t->sport);
	uint16_t dev_port  = ntohs(t->dport);
	uint32_t seq       = ntohl(t->seq);
	uint8_t  doff      = (t->off >> 4) * 4;
	if (doff < 20 || doff > len)
		return;
	const uint8_t *payload = p + doff;
	size_t plen = len - doff;

	if (t->flags & TH_SYN) {
		int fd = socket(AF_INET, SOCK_STREAM, 0);
		if (fd < 0) {
			mux_send_tcp(dev_port, host_port, 0, seq + 1, TH_RST | TH_ACK, NULL, 0);
			return;
		}
		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		int connected = 0;
		if (dev_port == 62078) {
			close(fd);
			fd = start_builtin_lockdown_pair();
			if (fd >= 0) connected = 1;
		} else if (dev_port == 62080) {
			close(fd);
			fd = start_builtin_afc_pair();
			if (fd >= 0) connected = 1;
		} else if (dev_port == 62081) {
			close(fd);
			fd = start_builtin_instproxy_pair();
			if (fd >= 0) connected = 1;
		} else if (dev_port == 62082) {
			close(fd);
			fd = start_builtin_sbs_pair();
			if (fd >= 0) connected = 1;
		} else if (dev_port == 62083) {
			close(fd);
			fd = start_builtin_screenshotr_pair();
			if (fd >= 0) connected = 1;
		}
		if (!connected && fd >= 0) {
			struct sockaddr_in sa;
			memset(&sa, 0, sizeof(sa));
			sa.sin_family = AF_INET;
			sa.sin_port   = htons(dev_port);
			sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
			if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) == 0)
				connected = 1;
		}
		if (!connected) {
			if (fd >= 0) close(fd);
			mux_send_tcp(dev_port, host_port, 0, seq + 1, TH_RST | TH_ACK, NULL, 0);
			return;
		}
		pthread_mutex_lock(&g_conn_lock);
		struct conn *c = find_conn(host_port, dev_port);
		if (c)
			close_conn_locked(c);
		for (int i = 0; i < MAX_CONNS && !c; i++) {
			if (!g_conns[i].used)
				c = &g_conns[i];
		}
		if (!c) {
			pthread_mutex_unlock(&g_conn_lock);
			close(fd);
			mux_send_tcp(dev_port, host_port, 0, seq + 1, TH_RST | TH_ACK, NULL, 0);
			return;
		}
		c->used = 1;
		c->fd = fd;
		c->host_port = host_port;
		c->dev_port = dev_port;
		c->my_seq = 1;
		c->peer_seq = seq + 1;
		uint32_t ps = c->peer_seq;
		pthread_mutex_unlock(&g_conn_lock);

		mux_send_tcp(dev_port, host_port, 0, ps, TH_SYN | TH_ACK, NULL, 0);
		pthread_t th;
		if (pthread_create(&th, NULL, conn_reader_thread, c) == 0)
			pthread_detach(th);
		return;
	}

	pthread_mutex_lock(&g_conn_lock);
	struct conn *c = find_conn(host_port, dev_port);
	if (!c) {
		pthread_mutex_unlock(&g_conn_lock);
		if (!(t->flags & TH_RST))
			mux_send_tcp(dev_port, host_port, 0, seq + (uint32_t)plen, TH_RST, NULL, 0);
		return;
	}
	if (t->flags & TH_RST) {
		close_conn_locked(c);
		pthread_mutex_unlock(&g_conn_lock);
		return;
	}
	int fd = c->fd;
	if (plen > 0) {
		c->peer_seq = seq + (uint32_t)plen;
		uint32_t ms = c->my_seq, ps = c->peer_seq;
		pthread_mutex_unlock(&g_conn_lock);
		size_t sent = 0;
		while (sent < plen) {
			ssize_t w = send(fd, payload + sent, plen - sent, 0);
			if (w <= 0) break;
			sent += (size_t)w;
		}
		mux_send_tcp(dev_port, host_port, ms, ps, TH_ACK, NULL, 0);
		if (t->flags & TH_FIN) {
			pthread_mutex_lock(&g_conn_lock);
			c = find_conn(host_port, dev_port);
			if (c) {
				c->peer_seq++;
				ms = c->my_seq; ps = c->peer_seq;
				close_conn_locked(c);
				pthread_mutex_unlock(&g_conn_lock);
				mux_send_tcp(dev_port, host_port, ms, ps, TH_FIN | TH_ACK, NULL, 0);
			} else {
				pthread_mutex_unlock(&g_conn_lock);
			}
		}
		return;
	}
	if (t->flags & TH_FIN) {
		c->peer_seq = seq + 1;
		uint32_t ms = c->my_seq, ps = c->peer_seq;
		close_conn_locked(c);
		pthread_mutex_unlock(&g_conn_lock);
		mux_send_tcp(dev_port, host_port, ms, ps, TH_FIN | TH_ACK, NULL, 0);
		return;
	}
	pthread_mutex_unlock(&g_conn_lock);
}

static void *mux_main_thread(void *arg __attribute__((unused)))
{
	uint8_t buf[MAX_USB_PKT];
	for (;;) {
		g_mux_fd = open("/dev/polaris_mux", O_RDWR);
		if (g_mux_fd < 0) {
			sleep(1);
			continue;
		}
		for (;;) {
			ssize_t n = read(g_mux_fd, buf, sizeof(buf));
			if (n < 8) {
				if (n < 0 && errno == EINTR) continue;
				usleep(10000);
				continue;
			}
			uint32_t proto = ntohl(*(uint32_t *)(buf + 0));
			uint32_t len   = ntohl(*(uint32_t *)(buf + 4));
			size_t hlen = 8;
			if (n >= 16 && ntohl(*(uint32_t *)(buf + 8)) == MUX_MAGIC) {
				g_v2 = 1;
				g_rx_seq = ntohs(*(uint16_t *)(buf + 12));
				hlen = 16;
			} else {
				g_v2 = 0;
			}
			if (len > (uint32_t)n) len = (uint32_t)n;
			if (len < hlen) continue;
			if (proto == MUX_PROTO_VERSION) {
				g_tx_seq = 0;
				g_rx_seq = 0;
				g_v2 = 0;
				mux_send_version(1, 0);
			} else if (proto == MUX_PROTO_TCP) {
				handle_tcp(buf + hlen, len - hlen);
			}
		}
		close(g_mux_fd);
		g_mux_fd = -1;
	}
	return NULL;
}
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/sysctl.h>
static void send_all(int fd, const void *buf, size_t len);

static int parse_argv(char *s, char **argv, int max_args)
{
	int argc = 0;
	while (*s && argc + 1 < max_args) {
		while (*s == ' ' || *s == '\t') s++;
		if (!*s) break;
		char *dst = s;
		argv[argc++] = dst;
		char quote = 0;
		while (*s) {
			if (quote) {
				if (*s == quote) { quote = 0; s++; }
				else { *dst++ = *s++; }
			} else if (*s == '"' || *s == '\'') {
				quote = *s++;
			} else if (*s == ' ' || *s == '\t') {
				s++;
				break;
			} else {
				*dst++ = *s++;
			}
		}
		*dst = '\0';
	}
	argv[argc] = NULL;
	return argc;
}

static int mkdir_p(const char *path, mode_t mode)
{
	char tmp[512];
	size_t len = strlen(path);
	if (len == 0 || len >= sizeof(tmp)) { errno = EINVAL; return -1; }
	memcpy(tmp, path, len + 1);
	for (char *q = tmp + 1; *q; q++) {
		if (*q == '/') {
			*q = '\0';
			mkdir(tmp, mode);
			*q = '/';
		}
	}
	if (mkdir(tmp, mode) < 0 && errno != EEXIST) return -1;
	return 0;
}

static int build_child_env_and_argv(char *cmdline, char **out_argv, int max_argv,
                                    char **out_env, int max_env)
{
	char *raw[64];
	int rawc = parse_argv(cmdline, raw, 64);
	int env_end = 0;
	while (env_end < rawc && raw[env_end][0] != '/' && strchr(raw[env_end], '=') != NULL) {
		env_end++;
	}
	int ec = 0;
	if (environ) {
		for (char **ep = environ; *ep && ec + 1 < max_env; ep++) {
			const char *eq = strchr(*ep, '=');
			size_t klen = eq ? (size_t)(eq - *ep) : strlen(*ep);
			int overridden = 0;
			for (int j = 0; j < env_end; j++) {
				const char *req = strchr(raw[j], '=');
				size_t rklen = req ? (size_t)(req - raw[j]) : 0;
				if (rklen == klen && strncmp(*ep, raw[j], klen) == 0) {
					overridden = 1;
					break;
				}
			}
			if (!overridden) out_env[ec++] = *ep;
		}
	}
	for (int j = 0; j < env_end && ec + 1 < max_env; j++) {
		out_env[ec++] = raw[j];
	}
	out_env[ec] = NULL;

	int ac = 0;
	for (int i = env_end; i < rawc && ac + 1 < max_argv; i++) {
		out_argv[ac++] = raw[i];
	}
	out_argv[ac] = NULL;
	return ac;
}

static void handle_spawn_cmd(int cfd, char *cmdline)
{
	char *argv[64];
	char *child_env[256];
	int argc = build_child_env_and_argv(cmdline, argv, 64, child_env, 256);
	if (argc < 1) {
		send_all(cfd, "ERR arg\n", 8);
		return;
	}
	chmod(argv[0], 0755);
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_addopen(&fa, 1, "/tmp/spawn.log", O_WRONLY|O_CREAT|O_TRUNC, 0644);
	posix_spawn_file_actions_adddup2(&fa, 1, 2);
	pid_t pid = 0;
	int rc = posix_spawn(&pid, argv[0], &fa, NULL, argv, child_env);
	posix_spawn_file_actions_destroy(&fa);
	char resp[64];
	int rl = snprintf(resp, sizeof(resp), rc == 0 ? "OK %d\n" : "ERR %d\n", rc == 0 ? (int)pid : rc);
	send_all(cfd, resp, (size_t)rl);
}

static void handle_exec_cmd(int cfd, char *cmdline)
{
	char *argv[64];
	char *child_env[256];
	int argc = build_child_env_and_argv(cmdline, argv, 64, child_env, 256);
	if (argc < 1) {
		send_all(cfd, "ERR arg\n", 8);
		return;
	}
	int pfd[2];
	if (pipe(pfd) < 0) {
		char err[64];
		snprintf(err, sizeof(err), "ERR pipe %d\n", errno);
		send_all(cfd, err, strlen(err));
		return;
	}
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 1);
	posix_spawn_file_actions_adddup2(&fa, pfd[1], 2);
	posix_spawn_file_actions_addclose(&fa, pfd[0]);
	posix_spawn_file_actions_addclose(&fa, pfd[1]);
	pid_t pid = 0;
	int rc = posix_spawn(&pid, argv[0], &fa, NULL, argv, child_env);
	posix_spawn_file_actions_destroy(&fa);
	close(pfd[1]);
	if (rc != 0) {
		close(pfd[0]);
		char err[64];
		snprintf(err, sizeof(err), "ERR %d\n", rc);
		send_all(cfd, err, strlen(err));
		return;
	}
	send_all(cfd, "OK\n", 3);
	char buf[4096];
	for (;;) {
		struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
		int pr = poll(&pf, 1, 30000);
		if (pr <= 0) {
			if (pr == 0) kill(pid, SIGTERM);
			break;
		}
		ssize_t r = read(pfd[0], buf, sizeof(buf));
		if (r <= 0) break;
		send_all(cfd, buf, (size_t)r);
	}
	close(pfd[0]);
	int status = 0;
	for (int i = 0; i < 20; i++) {
		if (waitpid(pid, &status, WNOHANG) != 0) break;
		usleep(50000);
	}
}

static void handle_sysctl_cmd(int cfd, char *args)
{
	while (*args == ' ') args++;
	char *sp = strchr(args, ' ');
	char *val = NULL;
	if (sp) {
		*sp = '\0';
		val = sp + 1;
		while (*val == ' ') val++;
		if (!*val) val = NULL;
	}
	if (!*args) {
		send_all(cfd, "ERR arg\n", 8);
		return;
	}
	if (val) {
		char *endp = NULL;
		long long iv = strtoll(val, &endp, 0);
		if (endp && *endp == '\0') {
			int32_t v32 = (int32_t)iv;
			if (sysctlbyname(args, NULL, NULL, &v32, sizeof(v32)) == 0) {
				send_all(cfd, "OK\n", 3);
				return;
			}
			int64_t v64 = (int64_t)iv;
			if (sysctlbyname(args, NULL, NULL, &v64, sizeof(v64)) == 0) {
				send_all(cfd, "OK\n", 3);
				return;
			}
		}
		if (sysctlbyname(args, NULL, NULL, val, strlen(val)) == 0) {
			send_all(cfd, "OK\n", 3);
		} else {
			char err[64];
			snprintf(err, sizeof(err), "ERR %d\n", errno);
			send_all(cfd, err, strlen(err));
		}
		return;
	}
	size_t len = 0;
	if (sysctlbyname(args, NULL, &len, NULL, 0) < 0) {
		char err[64];
		snprintf(err, sizeof(err), "ERR %d\n", errno);
		send_all(cfd, err, strlen(err));
		return;
	}
	if (len == 0) { send_all(cfd, "OK\n", 3); return; }
	if (len > 65536) len = 65536;
	uint8_t *buf = (uint8_t *)calloc(1, len + 2);
	if (!buf) { send_all(cfd, "ERR oom\n", 8); return; }
	if (sysctlbyname(args, buf, &len, NULL, 0) < 0) {
		int e = errno;
		free(buf);
		char err[64];
		snprintf(err, sizeof(err), "ERR %d\n", e);
		send_all(cfd, err, strlen(err));
		return;
	}
	int is_ascii = 1;
	size_t slen = len;
	if (slen > 0 && buf[slen - 1] == '\0') slen--;
	if (slen == 0) is_ascii = 0;
	for (size_t i = 0; i < slen; i++) {
		if (buf[i] != '\n' && buf[i] != '\t' && (buf[i] < 0x20 || buf[i] > 0x7e)) {
			is_ascii = 0;
			break;
		}
	}
	if (!is_ascii && len == 4) {
		int32_t v32;
		memcpy(&v32, buf, 4);
		char out[64];
		snprintf(out, sizeof(out), "OK %d\n", (int)v32);
		send_all(cfd, out, strlen(out));
	} else if (!is_ascii && len == 8) {
		int64_t v64;
		memcpy(&v64, buf, 8);
		char out[64];
		snprintf(out, sizeof(out), "OK %lld\n", (long long)v64);
		send_all(cfd, out, strlen(out));
	} else {
		send_all(cfd, "OK\n", 3);
		send_all(cfd, buf, slen);
		if (slen == 0 || buf[slen - 1] != '\n') send_all(cfd, "\n", 1);
	}
	free(buf);
}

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

static void *async_uicache_worker(void *arg) {
	(void)arg;
	ip_register_all_user_apps();
	return NULL;
}
static void kick_async_uicache(void) {
	pthread_t th;
	if (pthread_create(&th, NULL, async_uicache_worker, NULL) == 0) pthread_detach(th);
}


static void find_rec(int cfd, const char *dir, const char *sub, int depth)
{
	if (depth > 6) return;
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *de;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0) continue;
		char p[1024];
		snprintf(p, sizeof(p), "%s/%s", dir, de->d_name);
		if (strstr(de->d_name, sub)) {
			char row[1100];
			snprintf(row, sizeof(row), "%s\n", p);
			send_all(cfd, row, strlen(row));
		}
		if (de->d_type == DT_DIR) find_rec(cfd, p, sub, depth + 1);
	}
	closedir(d);
}

static void handle_xfer_client(int cfd)
{
	char line[4096];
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
	} else if (strncmp(line, "REFRESH_ICONS", 13) == 0) {
		ip_rm_rf("/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache");
		mkdir("/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache", 0755);
		chown("/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache", 276, 276);
		chmod("/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.lsd.iconscache/Library/Caches/com.apple.IconsCache", 0775);
		ip_register_all_user_apps();
		send_all(cfd, "OK\n", 3);
	} else if (strncmp(line, "SETTZ ", 6) == 0) {
		char tz[128] = {0}, dst[256] = {0};
		if (sscanf(line + 6, "%127s", tz) == 1) {
			snprintf(dst, sizeof(dst), "/var/db/timezone/zoneinfo/%s", tz);
			unlink("/private/var/db/timezone/localtime");
			if (symlink(dst, "/private/var/db/timezone/localtime") == 0) send_all(cfd, "OK\n", 3);
			else send_all(cfd, "ERR symlink\n", 12);
		} else send_all(cfd, "ERR arg\n", 8);
	} else if (strncmp(line, "SETTIME ", 8) == 0) {
		long long sec = strtoll(line + 8, NULL, 10);
		struct timeval tv = { .tv_sec = (time_t)sec, .tv_usec = 0 };
		if (settimeofday(&tv, NULL) == 0) send_all(cfd, "OK\n", 3);
		else send_all(cfd, "ERR time\n", 9);
	} else if (strncmp(line, "SPAWN ", 6) == 0) {
		handle_spawn_cmd(cfd, line + 6);
	} else if (strncmp(line, "UICACHE", 7) == 0) {
		kick_async_uicache();
		send_all(cfd, "OK\n", 3);
	} else if (strncmp(line, "EXEC ", 5) == 0) {
		handle_exec_cmd(cfd, line + 5);
	} else if (strncmp(line, "SYSCTL ", 7) == 0) {
		handle_sysctl_cmd(cfd, line + 7);
	} else if (strncmp(line, "CHMOD ", 6) == 0) {
		unsigned int mode = 0;
		char path[512] = {0};
		if (sscanf(line + 6, "%o %511[^\n]", &mode, path) == 2 && chmod(path, (mode_t)mode) == 0)
			send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "CHOWN ", 6) == 0) {
		int uid = -1, gid = -1;
		char path[512] = {0};
		if (sscanf(line + 6, "%d %d %511[^\n]", &uid, &gid, path) == 3 && chown(path, (uid_t)uid, (gid_t)gid) == 0)
			send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "MKDIR ", 6) == 0) {
		if (mkdir_p(line + 6, 0755) == 0) send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "RM ", 3) == 0) {
		if (unlink(line + 3) == 0 || rmdir(line + 3) == 0) send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "RENAME ", 7) == 0) {
		char a[512] = {0}, b[512] = {0};
		if (sscanf(line + 7, "%511s %511s", a, b) == 2 && rename(a, b) == 0)
			send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "KILL ", 5) == 0) {
		int pid = 0, sig = SIGTERM;
		if (sscanf(line + 5, "%d %d", &pid, &sig) >= 1 && pid > 1 && kill((pid_t)pid, sig) == 0)
			send_all(cfd, "OK\n", 3);
		else {
			char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err));
		}
	} else if (strncmp(line, "MKDIR ", 6) == 0) {
		const char *dir = line + 6;
		if (mkdir(dir, 0755) == 0 || errno == EEXIST) send_all(cfd, "OK\n", 3);
		else { char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err)); }
	} else if (strncmp(line, "KILLPID ", 8) == 0) {
		int pid = atoi(line + 8);
		if (pid > 1 && kill(pid, SIGKILL) == 0) send_all(cfd, "OK\n", 3);
		else { char err[64]; snprintf(err, sizeof(err), "ERR %d\n", errno); send_all(cfd, err, strlen(err)); }
	} else if (strcmp(line, "MEM") == 0) {
		uint64_t memsz = 0; size_t len = sizeof(memsz);
		sysctlbyname("hw.memsize", &memsz, &len, NULL, 0);
		char out[128];
		snprintf(out, sizeof(out), "OK hw.memsize=%llu (%llu MiB / %.2f GiB)\n",
			(unsigned long long)memsz, (unsigned long long)(memsz >> 20), memsz / (1024.0*1024.0*1024.0));
		send_all(cfd, out, strlen(out));
	} else if (strcmp(line, "FIXSYSAPPS") == 0) {
		dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
		dlopen("/System/Library/Frameworks/MobileCoreServices.framework/MobileCoreServices", RTLD_LAZY);
		Class cls = objc_getClass("LSApplicationWorkspace");
		id ws = cls ? ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("defaultWorkspace")) : nil;
		int ok_cnt = 0, total = 0;
		DIR *d = opendir("/Applications");
		if (d && ws) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				size_t nl = strlen(de->d_name);
				if (nl < 5 || strcmp(de->d_name + nl - 4, ".app") != 0) continue;
				char apath[512], ppath[512];
				snprintf(apath, sizeof(apath), "/Applications/%s", de->d_name);
				snprintf(ppath, sizeof(ppath), "%s/Info.plist", apath);
				int fd = open(ppath, O_RDONLY);
				if (fd < 0) continue;
				struct stat st; fstat(fd, &st);
				if (st.st_size <= 0 || st.st_size > 262144) { close(fd); continue; }
				uint8_t *buf = (uint8_t *)malloc((size_t)st.st_size);
				ssize_t nr = read(fd, buf, (size_t)st.st_size);
				close(fd);
				if (nr != st.st_size) { free(buf); continue; }
				CFDataRef data = CFDataCreate(NULL, buf, nr);
				free(buf);
				CFPropertyListRef pl = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
				CFRelease(data);
				if (!pl || CFGetTypeID(pl) != CFDictionaryGetTypeID()) { if (pl) CFRelease(pl); continue; }
				CFStringRef bid = (CFStringRef)CFDictionaryGetValue((CFDictionaryRef)pl, CFSTR("CFBundleIdentifier"));
				if (bid && CFGetTypeID(bid) == CFStringGetTypeID()) {
					total++;
					CFStringRef cf_path = CFStringCreateWithCString(NULL, apath, kCFStringEncodingUTF8);
					const void *keys[5] = {
						CFSTR("ApplicationType"), CFSTR("CFBundleIdentifier"),
						CFSTR("CodeInfoIdentifier"), CFSTR("Path"), CFSTR("IsPlaceholder")
					};
					const void *vals[5] = {
						CFSTR("System"), bid, bid, cf_path, kCFBooleanFalse
					};
					CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, vals, 5,
						&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
					BOOL ok = ((BOOL (*)(id, SEL, CFDictionaryRef))objc_msgSend)(ws, sel_registerName("registerApplicationDictionary:"), dict);
					if (ok) ok_cnt++;
					CFRelease(dict);
					CFRelease(cf_path);
				}
				CFRelease(pl);
			}
			closedir(d);
		}
		char out[128];
		snprintf(out, sizeof(out), "OK registered %d/%d system apps\n", ok_cnt, total);
		send_all(cfd, out, strlen(out));
	} else if (strcmp(line, "CLEARPH") == 0) {
		mkdir("/private/var/local/placeholders_bak", 0755);
		int moved = 0, cs_del = 0;
		DIR *d = opendir("/private/var/local/Apps");
		if (d) {
			struct dirent *de;
			while ((de = readdir(d)) != NULL) {
				if (de->d_name[0] == '.') continue;
				char udir[512];
				snprintf(udir, sizeof(udir), "/private/var/local/Apps/%s", de->d_name);
				DIR *sd = opendir(udir);
				if (!sd) continue;
				struct dirent *sde;
				int is_ph = 0;
				while ((sde = readdir(sd)) != NULL) {
					size_t nl = strlen(sde->d_name);
					if (nl < 5 || strcmp(sde->d_name + nl - 4, ".app") != 0) continue;
					char ph[600], sysapp[512];
					snprintf(ph, sizeof(ph), "%s/%s/PlaceholderEntitlements.plist", udir, sde->d_name);
					snprintf(sysapp, sizeof(sysapp), "/Applications/%s", sde->d_name);
					if (access(ph, F_OK) == 0 && access(sysapp, F_OK) == 0) { is_ph = 1; break; }
				}
				closedir(sd);
				if (is_ph) {
					char dst[512];
					snprintf(dst, sizeof(dst), "/private/var/local/placeholders_bak/%s", de->d_name);
					if (rename(udir, dst) == 0) moved++;
				}
			}
			closedir(d);
		}
		// Delete LaunchServices csstore files under /private/var/containers/Data/System/*/Library/Caches
		DIR *ds = opendir("/private/var/containers/Data/System");
		if (ds) {
			struct dirent *de;
			while ((de = readdir(ds)) != NULL) {
				if (de->d_name[0] == '.') continue;
				char cdir[512];
				snprintf(cdir, sizeof(cdir), "/private/var/containers/Data/System/%s/Library/Caches", de->d_name);
				DIR *cd = opendir(cdir);
				if (!cd) continue;
				struct dirent *cde;
				while ((cde = readdir(cd)) != NULL) {
					if (strstr(cde->d_name, "LaunchServices") && strstr(cde->d_name, ".csstore")) {
						char fp[600];
						snprintf(fp, sizeof(fp), "%s/%s", cdir, cde->d_name);
						if (unlink(fp) == 0) cs_del++;
					}
				}
				closedir(cd);
			}
			closedir(ds);
		}
		char out[128];
		snprintf(out, sizeof(out), "OK moved_placeholders=%d deleted_csstore=%d\n", moved, cs_del);
		send_all(cfd, out, strlen(out));
	} else if (strncmp(line, "FIND ", 5) == 0) {
		char *sp = strchr(line + 5, ' ');
		if (sp) { *sp = 0; send_all(cfd, "OK\n", 3); find_rec(cfd, line + 5, sp + 1, 0); }
		else send_all(cfd, "ERR\n", 4);
	} else if (strncmp(line, "RM ", 3) == 0) {
		int rc = unlink(line + 3);
		char out[64]; snprintf(out, sizeof(out), "RM rc=%d errno=%d\n", rc, errno);
		send_all(cfd, out, strlen(out));
	} else if (strcmp(line, "DF") == 0) {
		struct statvfs sv;
		char out[256];
		if (statvfs("/private/var", &sv) == 0) {
			unsigned long long tot = (unsigned long long)sv.f_blocks * sv.f_frsize;
			unsigned long long avail = (unsigned long long)sv.f_bavail * sv.f_frsize;
			unsigned long long freeb = (unsigned long long)sv.f_bfree * sv.f_frsize;
			snprintf(out, sizeof(out), "OK tot=%llu (%.2fGB) free=%llu (%.2fGB) avail=%llu (%.2fGB)\n",
				tot, tot / 1e9, freeb, freeb / 1e9, avail, avail / 1e9);
		} else {
			snprintf(out, sizeof(out), "ERR %d\n", errno);
		}
		send_all(cfd, out, strlen(out));
	} else if (strncmp(line, "RESIZE ", 7) == 0) {
		const char *dev = line + 7;
		void *h = dlopen("/System/Library/PrivateFrameworks/APFS.framework/APFS", RTLD_LAZY);
		char out[256];
		if (!h) {
			snprintf(out, sizeof(out), "ERR dlopen: %s\n", dlerror());
		} else {
			typedef int (*fn_t)(const char *, uint64_t);
			fn_t fn = (fn_t)dlsym(h, "APFSContainerResize");
			if (!fn) {
				snprintf(out, sizeof(out), "ERR dlsym\n");
			} else {
				int rc = fn(dev, 0ULL);
				snprintf(out, sizeof(out), "RESIZE %s -> rc=%d (errno=%d)\n", dev, rc, errno);
			}
		}
		send_all(cfd, out, strlen(out));
	} else if (strncmp(line, "RESTART", 7) == 0) {
		send_all(cfd, "OK\n", 3);
		close(cfd);
		_exit(0);
	} else {
		send_all(cfd, "ERR unknown\n", 12);
	}
	close(cfd);
}

static int sntp_sync_once(const char *ip)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	if (s < 0) return -1;
	struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	struct sockaddr_in dst;
	memset(&dst, 0, sizeof(dst));
	dst.sin_family = AF_INET;
	dst.sin_port = htons(123);
	dst.sin_addr.s_addr = inet_addr(ip);
	uint8_t pkt[48];
	memset(pkt, 0, sizeof(pkt));
	pkt[0] = 0x1b;
	if (sendto(s, pkt, sizeof(pkt), 0, (struct sockaddr *)&dst, sizeof(dst)) != (ssize_t)sizeof(pkt)) {
		close(s);
		return -1;
	}
	uint8_t resp[64];
	ssize_t n = recvfrom(s, resp, sizeof(resp), 0, NULL, NULL);
	close(s);
	if (n < 48) return -1;
	uint32_t ntp_sec = ((uint32_t)resp[40] << 24) | ((uint32_t)resp[41] << 16) |
	                   ((uint32_t)resp[42] << 8)  |  (uint32_t)resp[43];
	if (ntp_sec < 3900000000U) return -1;
	struct timeval now = { .tv_sec = (time_t)(ntp_sec - 2208988800U), .tv_usec = 0 };
	if (settimeofday(&now, NULL) == 0) return 0;
	return -1;
}


#include <dlfcn.h>
static void *polaris_ifnamer_thread(void *arg __attribute__((unused))) {
	for (int i = 0; i < 15; i++) {
		sleep(2);
		void *h = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_NOW);
		if (!h) continue;
		typedef const void *SCStoreRef;
		SCStoreRef (*sc_create)(CFAllocatorRef, CFStringRef, void *, void *) = dlsym(h, "SCDynamicStoreCreate");
		CFPropertyListRef (*sc_copy)(SCStoreRef, CFStringRef) = dlsym(h, "SCDynamicStoreCopyValue");
		Boolean (*sc_set)(SCStoreRef, CFStringRef, CFPropertyListRef) = dlsym(h, "SCDynamicStoreSetValue");
		if (!sc_create || !sc_copy || !sc_set) continue;
		SCStoreRef st = sc_create(NULL, CFSTR("polaris_ifnamer"), NULL, NULL);
		if (!st) continue;
		CFPropertyListRef cur = sc_copy(st, CFSTR("Plugin:InterfaceNamer"));
		if (cur) {
			CFRelease(cur);
			CFRelease(st);
			return NULL;
		}
		CFStringRef k = CFSTR("*COMPLETE*");
		CFTypeRef v = kCFBooleanTrue;
		CFDictionaryRef dict = CFDictionaryCreate(NULL, (const void **)&k, (const void **)&v, 1,
			&kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
		Boolean ok = sc_set(st, CFSTR("Plugin:InterfaceNamer"), dict);
		CFRelease(dict);
		CFRelease(st);
		if (ok) return NULL;
	}
	return NULL;
}

static void *ntp_sync_thread(void *arg __attribute__((unused)))
{
	static const char *servers[] = { "203.107.6.88", "106.55.184.199", "119.28.183.184", "17.253.84.125" };
	for (;;) {
		time_t cur = time(NULL);
		if (cur < 1700000000L) {
			for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]); i++) {
				if (sntp_sync_once(servers[i]) == 0) break;
			}
			sleep(3);
		} else {
			sleep(1800);
			for (size_t i = 0; i < sizeof(servers) / sizeof(servers[0]); i++) {
				if (sntp_sync_once(servers[i]) == 0) break;
			}
		}
	}
	return NULL;
}

static void *boot_uicache_thread(void *arg __attribute__((unused)))
{
	/* Wait for lsd to be online before registering persistent User apps */
	dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY);
	for (int i = 0; i < 40; i++) {
		sleep(2);
		Class cls = objc_getClass("LSApplicationWorkspace");
		if (cls) {
			id ws = ((id (*)(id, SEL))objc_msgSend)((id)cls, sel_registerName("defaultWorkspace"));
			id apps = ws ? ((id (*)(id, SEL))objc_msgSend)(ws, sel_registerName("allInstalledApplications")) : nil;
			unsigned long cnt = apps ? ((unsigned long (*)(id, SEL))objc_msgSend)(apps, sel_registerName("count")) : 0;
			if (cnt > 20) break;
		}
	}
	ip_register_all_user_apps();
	sleep(8);
	ip_register_all_user_apps();
	return NULL;
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	pthread_t mth;
	if (pthread_create(&mth, NULL, mux_main_thread, NULL) == 0)
		pthread_detach(mth);
	pthread_t uth;
	if (pthread_create(&uth, NULL, boot_uicache_thread, NULL) == 0)
		pthread_detach(uth);
	pthread_t nth;
	{ pthread_t ifn_tid; if (pthread_create(&ifn_tid, NULL, polaris_ifnamer_thread, NULL) == 0) pthread_detach(ifn_tid); }
	if (pthread_create(&nth, NULL, ntp_sync_thread, NULL) == 0)
		pthread_detach(nth);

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
