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
	t->win   = htons(0xffff);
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

int main(void)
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
	return 0;
}
