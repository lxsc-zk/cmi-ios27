/*
 * Shared QMI-over-QRTR client library for qmicli and cellulard.
 * Connects to /var/run/hot-qrtr.sock (multiplexed by wland onto MPSS node 0).
 *
 * PRIVACY: Never requests, parses, logs, or serializes IMEI, IMEISV, IMSI,
 * ICCID, or subscriber phone numbers (MSISDN).
 */
#include "qmi_cellular.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

static void wipe_sensitive(void *p, size_t n)
{
	volatile uint8_t *vp = (volatile uint8_t *)p;
	while (n--)
		*vp++ = 0;
}

static uint64_t mono_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)(ts.tv_nsec / 1000000ull);
}

static uint16_t rd_le16(const uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t rd_le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_le16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void wr_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v & 0xffu);
	p[1] = (uint8_t)((v >> 8) & 0xffu);
	p[2] = (uint8_t)((v >> 16) & 0xffu);
	p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static void copy_clean_ascii(char *dst, size_t cap, const uint8_t *src, size_t slen)
{
	if (!cap)
		return;
	size_t o = 0;
	for (size_t i = 0; i < slen && o + 1 < cap; i++) {
		uint8_t c = src[i];
		if (c == 0 || c == 0xff)
			break;
		if (c >= 0x20 && c < 0x7f)
			dst[o++] = (char)c;
	}
	while (o > 0 && dst[o - 1] == ' ')
		o--;
	dst[o] = '\0';
}

/* Decode 3GPP TS 31.102 EF_SPN (0x6F46): byte 0 = display condition, bytes 1..16 = name */
static void decode_ef_spn(char *dst, size_t cap, const uint8_t *raw, size_t rlen)
{
	dst[0] = '\0';
	if (rlen < 2 || !cap)
		return;
	const uint8_t *p = raw + 1;
	size_t n = rlen - 1;
	if (n >= 3 && p[0] == 0x80) {
		/* UCS2 big-endian */
		size_t o = 0;
		for (size_t i = 1; i + 1 < n && o + 1 < cap; i += 2) {
			if (p[i] == 0xff && p[i + 1] == 0xff)
				break;
			if (p[i] == 0x00 && p[i + 1] >= 0x20 && p[i + 1] < 0x7f)
				dst[o++] = (char)p[i + 1];
		}
		while (o > 0 && dst[o - 1] == ' ')
			o--;
		dst[o] = '\0';
		return;
	}
	copy_clean_ascii(dst, cap, p, n);
}

void cellular_state_init(struct cellular_state *st)
{
	memset(st, 0, sizeof(*st));
	snprintf(st->sim_state, sizeof(st->sim_state), "unknown");
	snprintf(st->app_type, sizeof(st->app_type), "none");
	snprintf(st->app_state, sizeof(st->app_state), "none");
	snprintf(st->radio_mode, sizeof(st->radio_mode), "unknown");
	snprintf(st->reg_state, sizeof(st->reg_state), "not_registered");
	snprintf(st->rat, sizeof(st->rat), "none");
	snprintf(st->last_call_state, sizeof(st->last_call_state), "idle");
	st->dms_mode_raw = 0xff;
}

int qmi_open(struct qmi_ctx *ctx, const char *sock_path)
{
	qmi_ind_fn saved_cb = ctx->ind_cb;
	void *saved_user = ctx->ind_user;
	on_voice_calls_changed_fn saved_vcb = ctx->on_voice_calls_changed;
	void *saved_vuser = ctx->voice_user;
	on_sms_received_fn saved_scb = ctx->on_sms_received;
	void *saved_suser = ctx->sms_user;
	uint16_t saved_rat = ctx->rat_mode_pref;
	wipe_sensitive(ctx, sizeof(*ctx));
	ctx->fd = -1;
	ctx->next_txn = 1;
	ctx->ind_cb = saved_cb;
	ctx->ind_user = saved_user;
	ctx->on_voice_calls_changed = saved_vcb;
	ctx->voice_user = saved_vuser;
	ctx->on_sms_received = saved_scb;
	ctx->sms_user = saved_suser;
	ctx->rat_mode_pref = saved_rat;

	const char *path = (sock_path && sock_path[0]) ? sock_path : "/dev/cmi_qrtr1";
	int fd = open(path, O_RDWR | O_NONBLOCK);
	if (fd < 0)
		return -1;
	ctx->fd = fd;
	return 0;
}

void qmi_close(struct qmi_ctx *ctx)
{
	if (ctx->fd >= 0) {
		close(ctx->fd);
		ctx->fd = -1;
	}
	ctx->rx_len = 0;
	ctx->ind_reg_mask = 0;
	ctx->provision_attempted = false;
	ctx->imei_checked = false;
	ctx->nas_pref_configured = false;
	ctx->nas_auto_reg_attempted = false;
	ctx->voice_initial_queried = false;
	ctx->voice_call_count = 0;
	wipe_sensitive(ctx->rx_buf, sizeof(ctx->rx_buf));
	wipe_sensitive(ctx->voice_calls, sizeof(ctx->voice_calls));
	memset(ctx->servers, 0, sizeof(ctx->servers));
}

static int send_all_nb(int fd, const void *buf, size_t len, unsigned timeout_ms)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0;
	uint64_t end = mono_ms() + timeout_ms;
	while (off < len) {
		ssize_t w = send(fd, p + off, len - off, 0);
		if (w > 0) {
			off += (size_t)w;
			continue;
		}
		if (w < 0 && errno == EINTR)
			continue;
		if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			uint64_t now = mono_ms();
			if (now >= end)
				return -1;
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			(void)poll(&pfd, 1, (int)(end - now));
			continue;
		}
		return -1;
	}
	return 0;
}

static void record_server(struct qmi_ctx *ctx, const struct hot_qrtr_msg *m)
{
	if (m->type == HOT_QRTR_TYPE_NEW_SERVER) {
		int free_idx = -1;
		for (int i = 0; i < QMI_MAX_SERVERS; i++) {
			if (ctx->servers[i].valid &&
			    ctx->servers[i].node == m->node &&
			    ctx->servers[i].port == m->port &&
			    ctx->servers[i].service == m->service) {
				free_idx = i;
				break;
			}
			if (!ctx->servers[i].valid && free_idx < 0)
				free_idx = i;
		}
		if (free_idx >= 0) {
			ctx->servers[free_idx].valid = true;
			ctx->servers[free_idx].service = m->service;
			ctx->servers[free_idx].instance = m->instance;
			ctx->servers[free_idx].node = m->node;
			ctx->servers[free_idx].port = m->port;
		}
	} else if (m->type == HOT_QRTR_TYPE_DEL_SERVER) {
		for (int i = 0; i < QMI_MAX_SERVERS; i++) {
			if (ctx->servers[i].valid &&
			    ctx->servers[i].node == m->node &&
			    ctx->servers[i].port == m->port) {
				uint32_t svc = ctx->servers[i].service;
				ctx->servers[i].valid = false;
				if (svc == QMI_SVC_DMS) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_DMS;
					ctx->imei_checked = false;
				} else if (svc == QMI_SVC_UIM) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_UIM;
					ctx->provision_attempted = false;
				} else if (svc == QMI_SVC_NAS) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_NAS;
					ctx->nas_pref_configured = false;
					ctx->nas_auto_reg_attempted = false;
				} else if (svc == QMI_SVC_WDS) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_WDS;
				} else if (svc == QMI_SVC_VOICE) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_VOICE;
					ctx->voice_initial_queried = false;
					wipe_sensitive(ctx->voice_calls, sizeof(ctx->voice_calls));
					ctx->voice_call_count = 0;
					hot_voice_write_shm(0, 0, 0);
				} else if (svc == QMI_SVC_WMS) {
					ctx->ind_reg_mask &= ~QMI_IND_MASK_WMS;
				}
			}
		}
	}
}

static uint32_t service_for_addr(const struct qmi_ctx *ctx, uint32_t node, uint32_t port)
{
	for (int i = 0; i < QMI_MAX_SERVERS; i++) {
		if (ctx->servers[i].valid &&
		    ctx->servers[i].node == node &&
		    ctx->servers[i].port == port)
			return ctx->servers[i].service;
	}
	return 0;
}

static const struct qmi_srv_record *find_service_rec(const struct qmi_ctx *ctx, uint32_t service)
{
	const struct qmi_srv_record *fallback = NULL;
	for (int i = 0; i < QMI_MAX_SERVERS; i++) {
		if (!ctx->servers[i].valid || ctx->servers[i].service != service)
			continue;
		/* Prefer QMI instance 0 (low byte = version, upper = instance) if multiple exist */
		if ((ctx->servers[i].instance >> 8) == 0)
			return &ctx->servers[i];
		if (!fallback)
			fallback = &ctx->servers[i];
	}
	return fallback;
}

bool qmi_has_service(const struct qmi_ctx *ctx, uint32_t service)
{
	return find_service_rec(ctx, service) != NULL;
}

static int pump_once(struct qmi_ctx *ctx, uint32_t want_svc, uint16_t want_txn,
		     uint16_t want_msg, uint8_t *rsp_tlvs, size_t rsp_cap,
		     size_t *rsp_len, bool *got_rsp)
{
	if (ctx->fd < 0)
		return -1;
	uint8_t pkt[4096];
	for (int iter = 0; iter < 64; iter++) {
		ssize_t r = read(ctx->fd, pkt, sizeof(pkt));
		if (r <= 0) {
			if (r < 0 && errno == EINTR)
				continue;
			if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;
			return -1;
		}
		if (r < 16 || pkt[0] != 3u)
			continue;
		uint8_t qtype = pkt[1];
		uint32_t qlen = rd_le32(pkt + 4);
		uint16_t snode = rd_le16(pkt + 8);
		uint16_t sport = rd_le16(pkt + 10);
		if ((qtype == 4u || qtype == 5u) && r >= 36) {
			struct hot_qrtr_msg hdr;
			memset(&hdr, 0, sizeof(hdr));
			hdr.type = (qtype == 4u) ? HOT_QRTR_TYPE_NEW_SERVER : HOT_QRTR_TYPE_DEL_SERVER;
			hdr.service  = rd_le32(pkt + 20);
			hdr.instance = rd_le32(pkt + 24);
			hdr.node     = rd_le32(pkt + 28);
			hdr.port     = rd_le32(pkt + 32);
			record_server(ctx, &hdr);
		} else if (qtype == 1u && qlen >= 7 && (size_t)(16u + qlen) <= (size_t)r) {
			const uint8_t *p = pkt + 16;
			uint8_t flags = p[0];
			uint16_t txn = rd_le16(p + 1);
			uint16_t msg_id = rd_le16(p + 3);
			uint16_t mlen = rd_le16(p + 5);
			size_t avail_tlv = qlen - 7;
			if (mlen < avail_tlv)
				avail_tlv = mlen;
			uint32_t svc = service_for_addr(ctx, snode, sport);
			if ((flags & QMI_FLG_IND) && ctx->ind_cb && svc) {
				ctx->ind_cb(ctx, svc, msg_id, p + 7, avail_tlv, ctx->ind_user);
			} else if ((flags & QMI_FLG_RSP) && want_txn &&
				   svc == want_svc && txn == want_txn && msg_id == want_msg) {
				if (rsp_tlvs && rsp_cap > 0) {
					size_t cp = avail_tlv < rsp_cap ? avail_tlv : rsp_cap;
					memcpy(rsp_tlvs, p + 7, cp);
					if (rsp_len)
						*rsp_len = cp;
				} else if (rsp_len) {
					*rsp_len = 0;
				}
				if (got_rsp)
					*got_rsp = true;
			}
		}
		wipe_sensitive(pkt, (size_t)r);
	}
	return 0;
}

int qmi_drain_rx(struct qmi_ctx *ctx, unsigned wait_ms)
{
	if (ctx->fd < 0)
		return -1;
	if (wait_ms > 0)
		usleep((useconds_t)wait_ms * 1000u);
	return pump_once(ctx, 0, 0, 0, NULL, 0, NULL, NULL);
}

int qmi_sync_servers(struct qmi_ctx *ctx, unsigned wait_ms)
{
	uint64_t end = mono_ms() + wait_ms;
	do {
		if (qmi_drain_rx(ctx, 20) < 0)
			return -1;
		if (qmi_has_service(ctx, QMI_SVC_DMS) &&
		    qmi_has_service(ctx, QMI_SVC_UIM) &&
		    qmi_has_service(ctx, QMI_SVC_NAS))
			return 0;
	} while (mono_ms() < end);
	return 0;
}

const uint8_t *qmi_tlv_find(const uint8_t *buf, size_t len, uint8_t type, uint16_t *out_len)
{
	size_t off = 0;
	while (off + 3 <= len) {
		uint8_t t = buf[off];
		uint16_t l = rd_le16(buf + off + 1);
		if (off + 3 + l > len)
			break;
		if (t == type) {
			if (out_len)
				*out_len = l;
			return buf + off + 3;
		}
		off += 3 + l;
	}
	return NULL;
}

int qmi_check_result(const uint8_t *tlvs, size_t len, uint16_t *qmi_err)
{
	uint16_t rlen = 0;
	const uint8_t *r = qmi_tlv_find(tlvs, len, 0x02, &rlen);
	if (!r || rlen < 4) {
		if (qmi_err)
			*qmi_err = 0;
		return 0;
	}
	uint16_t res = rd_le16(r);
	uint16_t err = rd_le16(r + 2);
	if (qmi_err)
		*qmi_err = err;
	return res == 0 ? 0 : -1;
}

int qmi_tlv_put(uint8_t *buf, size_t cap, size_t *off, uint8_t type,
		const void *val, uint16_t vlen)
{
	if (*off + 3 + vlen > cap)
		return -1;
	buf[*off] = type;
	wr_le16(buf + *off + 1, vlen);
	if (vlen && val)
		memcpy(buf + *off + 3, val, vlen);
	*off += 3 + vlen;
	return 0;
}

int qmi_request(struct qmi_ctx *ctx, uint32_t service, uint16_t msg_id,
		const uint8_t *req_tlvs, size_t req_len,
		uint8_t *rsp_tlvs, size_t rsp_cap, size_t *rsp_len,
		unsigned timeout_ms)
{
	if (ctx->fd < 0 || req_len > 4096)
		return -1;
	const struct qmi_srv_record *srv = find_service_rec(ctx, service);
	if (!srv)
		return -ENOENT;

	uint16_t txn = ctx->next_txn++;
	if (!txn)
		txn = ctx->next_txn++;

	uint32_t qmi_len = (uint32_t)(7 + req_len);
	uint32_t padded = (qmi_len + 3u) & ~3u;
	uint8_t frame[16 + 7 + 4096 + 4];
	memset(frame, 0, 16 + padded);
	frame[0] = 3u; /* QRTR_PROTO_VER_2 */
	frame[1] = 1u; /* QRTR_TYPE_DATA */
	wr_le32(frame + 4, qmi_len);
	wr_le16(frame + 8, 1u);       /* local node 1 */
	wr_le16(frame + 10, 0x4020u); /* cmi-cellulard port 0x4020 */
	wr_le16(frame + 12, (uint16_t)srv->node);
	wr_le16(frame + 14, (uint16_t)srv->port);
	uint8_t *q = frame + 16;
	q[0] = QMI_FLG_REQ;
	wr_le16(q + 1, txn);
	wr_le16(q + 3, msg_id);
	wr_le16(q + 5, (uint16_t)req_len);
	if (req_len && req_tlvs)
		memcpy(q + 7, req_tlvs, req_len);

	ssize_t wr = write(ctx->fd, frame, 16 + padded);
	wipe_sensitive(frame, 16 + padded);
	if (wr < 0)
		return -EIO;

	bool got_rsp = false;
	uint64_t end = mono_ms() + (timeout_ms ? timeout_ms : 1500);
	while (!got_rsp) {
		if (pump_once(ctx, service, txn, msg_id, rsp_tlvs, rsp_cap, rsp_len, &got_rsp) < 0)
			return -EIO;
		if (got_rsp)
			return 0;
		uint64_t now = mono_ms();
		if (now >= end)
			return -ETIMEDOUT;
		usleep(5000);
	}
	return 0;
}

/* ---- PLMN fallback lookup for common carriers when SIM/NITZ omits ASCII name ---- */
static const char *lookup_plmn_fallback(const char *mcc, const char *mnc)
{
	static const struct { const char *mcc; const char *mnc; const char *name; } tbl[] = {
		/* China (460) */
		{ "460", "00", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8" },
		{ "460", "02", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8" },
		{ "460", "04", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8" },
		{ "460", "07", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8" },
		{ "460", "08", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8" },
		{ "460", "01", "\xe4\xb8\xad\xe5\x9b\xbd\xe8\x81\x94\xe9\x80\x9a" },
		{ "460", "06", "\xe4\xb8\xad\xe5\x9b\xbd\xe8\x81\x94\xe9\x80\x9a" },
		{ "460", "09", "\xe4\xb8\xad\xe5\x9b\xbd\xe8\x81\x94\xe9\x80\x9a" },
		{ "460", "03", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\x94\xb5\xe4\xbf\xa1" },
		{ "460", "05", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\x94\xb5\xe4\xbf\xa1" },
		{ "460", "11", "\xe4\xb8\xad\xe5\x9b\xbd\xe7\x94\xb5\xe4\xbf\xa1" },
		{ "460", "15", "\xe4\xb8\xad\xe5\x9b\xbd\xe5\xb9\xbf\xe7\x94\xb5" },
		/* India (404 / 405) */
		{ "405", "840", "Jio" }, { "405", "854", "Jio" }, { "405", "855", "Jio" },
		{ "405", "856", "Jio" }, { "405", "857", "Jio" }, { "405", "858", "Jio" },
		{ "405", "859", "Jio" }, { "405", "860", "Jio" }, { "405", "861", "Jio" },
		{ "405", "862", "Jio" }, { "405", "863", "Jio" }, { "405", "864", "Jio" },
		{ "405", "865", "Jio" }, { "405", "866", "Jio" }, { "405", "867", "Jio" },
		{ "405", "868", "Jio" }, { "405", "869", "Jio" }, { "405", "870", "Jio" },
		{ "405", "871", "Jio" }, { "405", "872", "Jio" }, { "405", "873", "Jio" },
		{ "405", "874", "Jio" },
		{ "404", "10", "Airtel" }, { "404", "31", "Airtel" }, { "404", "40", "Airtel" },
		{ "404", "45", "Airtel" }, { "404", "49", "Airtel" }, { "404", "70", "Airtel" },
		{ "404", "90", "Airtel" }, { "404", "92", "Airtel" }, { "404", "93", "Airtel" },
		{ "404", "94", "Airtel" }, { "404", "95", "Airtel" }, { "404", "96", "Airtel" },
		{ "404", "97", "Airtel" }, { "404", "98", "Airtel" }, { "405", "51", "Airtel" },
		{ "405", "52", "Airtel" }, { "405", "53", "Airtel" }, { "405", "54", "Airtel" },
		{ "405", "55", "Airtel" }, { "405", "56", "Airtel" },
		{ "404", "04", "Vi India" }, { "404", "05", "Vi India" }, { "404", "11", "Vi India" },
		{ "404", "13", "Vi India" }, { "404", "15", "Vi India" }, { "404", "20", "Vi India" },
		{ "404", "22", "Vi India" }, { "404", "27", "Vi India" }, { "404", "30", "Vi India" },
		{ "404", "43", "Vi India" }, { "404", "46", "Vi India" }, { "404", "84", "Vi India" },
		{ "404", "86", "Vi India" }, { "404", "88", "Vi India" },
		{ "404", "34", "BSNL" }, { "404", "38", "BSNL" }, { "404", "51", "BSNL" },
		{ "404", "53", "BSNL" }, { "404", "54", "BSNL" }, { "404", "55", "BSNL" },
		{ "404", "57", "BSNL" }, { "404", "58", "BSNL" }, { "404", "59", "BSNL" },
		{ "404", "62", "BSNL" }, { "404", "64", "BSNL" }, { "404", "66", "BSNL" },
		{ "404", "71", "BSNL" }, { "404", "72", "BSNL" }, { "404", "73", "BSNL" },
		{ "404", "74", "BSNL" }, { "404", "75", "BSNL" }, { "404", "76", "BSNL" },
		{ "404", "77", "BSNL" }, { "404", "80", "BSNL" }, { "404", "81", "BSNL" },
		/* US / EU / Global */
		{ "310", "260", "T-Mobile" }, { "310", "410", "AT&T" }, { "311", "480", "Verizon" },
		{ "234", "10", "O2 - UK" }, { "234", "15", "Vodafone UK" }, { "234", "30", "EE" },
		{ "262", "01", "Telekom.de" }, { "262", "02", "Vodafone.de" }, { "262", "03", "o2 - de" },
	};
	if (!mcc[0] || !mnc[0])
		return NULL;
	int mnc_num = atoi(mnc);
	for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
		if (!strcmp(mcc, tbl[i].mcc) &&
		    (!strcmp(mnc, tbl[i].mnc) || atoi(tbl[i].mnc) == mnc_num))
			return tbl[i].name;
	}
	return NULL;
}

static const char *dms_mode_str(uint8_t m)
{
	switch (m) {
	case 0: return "online";
	case 1: return "low_power";
	case 2: return "factory_test";
	case 3: return "offline";
	case 4: return "resetting";
	case 5: return "shutting_down";
	case 6: return "persistent_low_power";
	case 7: return "mode_only_low_power";
	default: return "unknown";
	}
}

static const char *nas_reg_str(uint8_t r)
{
	switch (r) {
	case 0: return "not_registered";
	case 1: return "registered";
	case 2: return "searching";
	case 3: return "denied";
	default: return "unknown";
	}
}

static const char *nas_rat_str(int8_t rif)
{
	switch (rif) {
	case 1:  return "cdma_1x";
	case 2:  return "evdo";
	case 4:  return "gsm";
	case 5:  return "umts";
	case 8:  return "lte";
	case 9:  return "tdscdma";
	case 12: return "5g_nr";
	default: return "none";
	}
}

void cellular_recompute_derived(struct cellular_state *st)
{
	/* Resolve operator_name priority: PLMN table for MCC 460 (avoids UTF-16LE garble) -> serving PLMN -> SPN -> home -> MCC-MNC */
	const char *best = NULL;
	if (strcmp(st->mcc, "460") == 0)
		best = lookup_plmn_fallback(st->mcc, st->mnc);
	if (!best || !best[0]) {
		if (st->plmn_name[0])
			best = st->plmn_name;
		else if (st->spn_name[0])
			best = st->spn_name;
		else if (st->home_name[0])
			best = st->home_name;
		else
			best = lookup_plmn_fallback(st->mcc, st->mnc);
	}

	if (best && best[0]) {
		snprintf(st->operator_name, sizeof(st->operator_name), "%s", best);
	} else if (st->mcc[0] && st->mnc[0]) {
		snprintf(st->operator_name, sizeof(st->operator_name), "%s %s", st->mcc, st->mnc);
	} else {
		st->operator_name[0] = '\0';
	}

	/* Compute 0..4 signal bars from LTE/NR RSRP (primary) or RSSI (fallback) */
	if (!st->sim_present || st->reg_state_raw != 1 ||
	    (st->dms_mode_raw != 0 && st->dms_mode_raw != 0xff)) {
		st->bars_0_to_4 = 0;
		return;
	}
	if (st->has_rsrp && st->rsrp_dbm >= -145 && st->rsrp_dbm <= -40) {
		if (st->rsrp_dbm >= -85)
			st->bars_0_to_4 = 4;
		else if (st->rsrp_dbm >= -95)
			st->bars_0_to_4 = 3;
		else if (st->rsrp_dbm >= -105)
			st->bars_0_to_4 = 2;
		else if (st->rsrp_dbm >= -122)
			st->bars_0_to_4 = 1;
		else
			st->bars_0_to_4 = 0;
	} else if (st->has_rssi && st->rssi_dbm >= -120 && st->rssi_dbm <= -30) {
		if (st->rssi_dbm >= -70)
			st->bars_0_to_4 = 4;
		else if (st->rssi_dbm >= -80)
			st->bars_0_to_4 = 3;
		else if (st->rssi_dbm >= -90)
			st->bars_0_to_4 = 2;
		else if (st->rssi_dbm >= -104)
			st->bars_0_to_4 = 1;
		else
			st->bars_0_to_4 = 0;
	} else {
		/* Registered on cell, signal info pending -> show 1 bar minimum */
		st->bars_0_to_4 = 1;
	}
}

int qmi_dms_set_operating_mode_ex(struct qmi_ctx *ctx, uint8_t mode, uint16_t *out_qmi_err)
{
	uint8_t req[8], rsp[256];
	size_t req_len = 0, rsp_len = 0;
	if (out_qmi_err)
		*out_qmi_err = 0;
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &mode, 1);
	int rc = qmi_request(ctx, QMI_SVC_DMS, QMI_DMS_SET_OPERATING_MODE,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 3000);
	if (rc < 0) {
		if (out_qmi_err)
			*out_qmi_err = 0xffffu;
		return rc;
	}
	return qmi_check_result(rsp, rsp_len, out_qmi_err);
}

int qmi_dms_set_operating_mode(struct qmi_ctx *ctx, uint8_t mode)
{
	return qmi_dms_set_operating_mode_ex(ctx, mode, NULL);
}

/* Parse UIM Card Status TLV 0x10 (shared by UIM_GET_CARD_STATUS and UIM_STATUS_CHANGE_IND) */
static void parse_uim_card_status(struct qmi_ctx *ctx, struct cellular_state *st,
				  const uint8_t *v, size_t vlen,
				  uint8_t *out_aid, uint8_t *out_aid_len,
				  int *out_slot_idx, uint8_t *out_app_type)
{
	if (out_aid_len) *out_aid_len = 0;
	if (out_slot_idx) *out_slot_idx = -1;
	if (out_app_type) *out_app_type = 0;

	if (vlen < 9)
		return;
	uint16_t idx_gw_pri = rd_le16(v + 0);
	uint8_t gw_slot = (uint8_t)((idx_gw_pri >> 8) & 0xffu);
	uint8_t gw_app = (uint8_t)(idx_gw_pri & 0xffu);
	uint8_t num_slots = v[8];
	st->gw_provisioned = (idx_gw_pri != 0xffffu);

	size_t off = 9;
	bool found_present = false;

	for (uint8_t s = 0; s < num_slots; s++) {
		if (off + 6 > vlen)
			break;
		uint8_t card_state = v[off + 0];
		uint8_t upin_state = v[off + 1];
		uint8_t upin_retries = v[off + 2];
		uint8_t upuk_retries = v[off + 3];
		uint8_t err_code = v[off + 4];
		uint8_t num_app = v[off + 5];
		off += 6;

		uint8_t best_app_type = 0;
		uint8_t best_app_state = 0;
		uint8_t best_pin1_state = upin_state;
		uint8_t best_pin1_ret = upin_retries;
		uint8_t best_puk1_ret = upuk_retries;
		uint8_t best_aid[32];
		uint8_t best_aid_len = 0;
		bool gw_app_locked = false;
		bool has_gw_target = (idx_gw_pri != 0xffffu && gw_slot == s && gw_app < num_app);

		for (uint8_t a = 0; a < num_app; a++) {
			if (off + 7 > vlen) {
				off = vlen;
				break;
			}
			uint8_t app_type = v[off + 0];
			uint8_t app_state = v[off + 1];
			uint8_t aid_len = v[off + 6];
			off += 7;
			if (off + aid_len + 7 > vlen) {
				off = vlen;
				break;
			}
			const uint8_t *aid_ptr = v + off;
			off += aid_len;
			uint8_t univ_pin = v[off + 0];
			uint8_t pin1_state = v[off + 1];
			uint8_t pin1_ret = v[off + 2];
			uint8_t puk1_ret = v[off + 3];
			off += 7;

			bool pick = false;
			if (has_gw_target) {
				if (a == gw_app) {
					pick = true;
					gw_app_locked = true;
				}
			} else if (!gw_app_locked) {
				/* Prefer first USIM (2) over first SIM (1) over others */
				if ((app_type == 2 && best_app_type != 2) ||
				    (app_type == 1 && best_app_type == 0) ||
				    best_app_type == 0)
					pick = true;
			}
			if (pick) {
				best_app_type = app_type;
				best_app_state = app_state;
				if (!univ_pin) {
					best_pin1_state = pin1_state;
					best_pin1_ret = pin1_ret;
					best_puk1_ret = puk1_ret;
				}
				best_aid_len = aid_len < sizeof(best_aid) ? aid_len : sizeof(best_aid);
				if (best_aid_len)
					memcpy(best_aid, aid_ptr, best_aid_len);
			}
		}

		/* card_state == 1 means physically present and ATR succeeded */
		if (card_state == 1 && (!found_present || has_gw_target)) {
			found_present = true;
			st->sim_present = true;
			st->sim_slot = (int)s + 1;
			st->pin1_retries = best_pin1_ret;
			st->puk1_retries = best_puk1_ret;

			if (best_app_type == 2)
				snprintf(st->app_type, sizeof(st->app_type), "usim");
			else if (best_app_type == 1)
				snprintf(st->app_type, sizeof(st->app_type), "sim");
			else
				snprintf(st->app_type, sizeof(st->app_type), "other");

			switch (best_app_state) {
			case 7:
				snprintf(st->app_state, sizeof(st->app_state), "ready");
				snprintf(st->sim_state, sizeof(st->sim_state), "present");
				break;
			case 5:
				snprintf(st->app_state, sizeof(st->app_state), "subscription_ready");
				snprintf(st->sim_state, sizeof(st->sim_state), "present");
				break;
			case 6:
				snprintf(st->app_state, sizeof(st->app_state), "illegal");
				snprintf(st->sim_state, sizeof(st->sim_state), "present");
				break;
			case 2:
				snprintf(st->app_state, sizeof(st->app_state), "pin1_req");
				snprintf(st->sim_state, sizeof(st->sim_state), "pin_locked");
				break;
			case 3:
				snprintf(st->app_state, sizeof(st->app_state), "puk1_req");
				snprintf(st->sim_state, sizeof(st->sim_state), "puk_locked");
				break;
			case 4:
				snprintf(st->app_state, sizeof(st->app_state), "perso_req");
				snprintf(st->sim_state, sizeof(st->sim_state), "network_locked");
				break;
			case 1:
				snprintf(st->app_state, sizeof(st->app_state), "detected");
				snprintf(st->sim_state, sizeof(st->sim_state), "present");
				break;
			default:
				snprintf(st->app_state, sizeof(st->app_state),
					 best_pin1_state == 1 ? "pin1_req" : "unknown");
				snprintf(st->sim_state, sizeof(st->sim_state), "present");
				break;
			}

			if (out_slot_idx) *out_slot_idx = (int)s;
			if (out_app_type) *out_app_type = best_app_type;
			if (out_aid && out_aid_len && best_aid_len) {
				memcpy(out_aid, best_aid, best_aid_len);
				*out_aid_len = best_aid_len;
			}
		} else if (!found_present && s == 0) {
			/* Record slot 1 empty/error reason if no SIM in any slot */
			st->sim_present = false;
			st->sim_slot = 0;
			snprintf(st->app_type, sizeof(st->app_type), "none");
			snprintf(st->app_state, sizeof(st->app_state), "none");
			if (card_state == 0 || (card_state == 2 && (err_code == 3 || err_code == 6 || err_code == 1)))
				snprintf(st->sim_state, sizeof(st->sim_state), "absent");
			else
				snprintf(st->sim_state, sizeof(st->sim_state), "absent");
		}
	}
	(void)ctx;
}

static void uim_read_spn(struct qmi_ctx *ctx, struct cellular_state *st,
			 int slot_idx, uint8_t app_type, const uint8_t *aid, uint8_t aid_len)
{
	if (!st->sim_present ||
	    (strcmp(st->app_state, "ready") != 0 && strcmp(st->app_state, "subscription_ready") != 0))
		return;
	uint8_t req[64], rsp[256];
	size_t req_len = 0, rsp_len = 0;

	/* TLV 0x01: Session Info. Use primary GW (0x00, aid_len=0) if provisioned, else slot non-prov */
	uint8_t sess[34];
	size_t sess_len = 0;
	if (st->gw_provisioned) {
		sess[0] = 0x00;
		sess[1] = 0x00;
		sess_len = 2;
	} else if (slot_idx >= 0 && aid_len > 0 && aid_len <= 32) {
		sess[0] = (slot_idx == 0) ? 0x06 : 0x07;
		sess[1] = aid_len;
		memcpy(sess + 2, aid, aid_len);
		sess_len = 2 + aid_len;
	} else {
		return;
	}
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, sess, (uint16_t)sess_len);

	/* TLV 0x02: File ID 0x6F46 (EF_SPN) under MF 3F00 + ADF_USIM 7FFF (or DF_GSM 7F20) */
	uint8_t fid[7];
	wr_le16(fid, 0x6f46u);
	fid[2] = 4;
	fid[3] = 0x00; fid[4] = 0x3f;
	if (app_type == 1) {
		fid[5] = 0x20; fid[6] = 0x7f;
	} else {
		fid[5] = 0xff; fid[6] = 0x7f;
	}
	qmi_tlv_put(req, sizeof(req), &req_len, 0x02, fid, sizeof(fid));

	/* TLV 0x03: Read Transparent offset=0, length=0 (whole file) */
	uint8_t rd[4] = { 0, 0, 0, 0 };
	qmi_tlv_put(req, sizeof(req), &req_len, 0x03, rd, sizeof(rd));

	if (qmi_request(ctx, QMI_SVC_UIM, QMI_UIM_READ_TRANSPARENT,
			req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
	    qmi_check_result(rsp, rsp_len, NULL) == 0) {
		uint16_t clen = 0;
		const uint8_t *cv = qmi_tlv_find(rsp, rsp_len, 0x11, &clen);
		if (cv && clen >= 2) {
			uint16_t n = rd_le16(cv);
			if ((size_t)n + 2 <= clen)
				decode_ef_spn(st->spn_name, sizeof(st->spn_name), cv + 2, n);
		}
	}
}

static void parse_nas_serving(struct cellular_state *st, const uint8_t *tlvs, size_t len)
{
	uint16_t l = 0;
	const uint8_t *v = qmi_tlv_find(tlvs, len, 0x01, &l);
	if (v && l >= 5) {
		st->reg_state_raw = v[0];
		snprintf(st->reg_state, sizeof(st->reg_state), "%s", nas_reg_str(v[0]));
		st->cs_attached = (v[1] == 1);
		st->ps_attached = (v[2] == 1);
		uint8_t nrif = v[4];
		int8_t best_rif = 0;
		for (uint8_t i = 0; i < nrif && (size_t)(5 + i) < l; i++) {
			int8_t rif = (int8_t)v[5 + i];
			if (rif > best_rif)
				best_rif = rif;
		}
		snprintf(st->rat, sizeof(st->rat), "%s", nas_rat_str(best_rif));
	}
	/* TLV 0x10: Roaming Indicator (0 = roaming ON, 1 = home/OFF in 3GPP2/QMI NAS) */
	v = qmi_tlv_find(tlvs, len, 0x10, &l);
	if (v && l >= 1)
		st->roaming = (v[0] == 0);

	/* Check TLV 0x21 for 3-digit MNC flag */
	bool mnc_3dig = false;
	v = qmi_tlv_find(tlvs, len, 0x21, &l);
	if (v && l >= 5)
		mnc_3dig = (v[4] != 0);

	/* TLV 0x12: Current PLMN (uint16 mcc, uint16 mnc, uint8 desc_len, char desc[]) */
	v = qmi_tlv_find(tlvs, len, 0x12, &l);
	if (v && l >= 5) {
		uint16_t mcc = rd_le16(v);
		uint16_t mnc = rd_le16(v + 2);
		uint8_t dlen = v[4];
		if (mcc >= 100 && mcc <= 999)
			snprintf(st->mcc, sizeof(st->mcc), "%03u", mcc);
		if (mnc <= 999) {
			if (mnc_3dig || mnc >= 100)
				snprintf(st->mnc, sizeof(st->mnc), "%03u", mnc);
			else
				snprintf(st->mnc, sizeof(st->mnc), "%02u", mnc);
		}
		if (dlen > 0 && (size_t)(5 + dlen) <= l)
			copy_clean_ascii(st->plmn_name, sizeof(st->plmn_name), v + 5, dlen);
	}
}

static void parse_nas_sys_info(struct cellular_state *st, const uint8_t *tlvs, size_t len)
{
	uint16_t l = 0;
	const uint8_t *nr_srv = qmi_tlv_find(tlvs, len, 0x4a, &l);
	if (nr_srv && l >= 1 && nr_srv[0] == 2) {
		st->reg_state_raw = 1;
		snprintf(st->reg_state, sizeof(st->reg_state), "registered");
		snprintf(st->rat, sizeof(st->rat), "5g_nr");
	}
	const uint8_t *lte_srv = qmi_tlv_find(tlvs, len, 0x14, &l);
	if (lte_srv && l >= 1 && lte_srv[0] == 2) {
		st->reg_state_raw = 1;
		snprintf(st->reg_state, sizeof(st->reg_state), "registered");
		if (!strcmp(st->rat, "none"))
			snprintf(st->rat, sizeof(st->rat), "lte");
	}
	/* 5G NSA (EN-DC): TLV 0x47 endc_available=1 && TLV 0x48 dcnr_restriction==0 */
	const uint8_t *endc = qmi_tlv_find(tlvs, len, 0x47, &l);
	const uint8_t *dcnr = qmi_tlv_find(tlvs, len, 0x48, &l);
	if (st->reg_state_raw == 1 && endc && endc[0] != 0 && (!dcnr || dcnr[0] == 0)) {
		snprintf(st->rat, sizeof(st->rat), "5g_nr");
	}
	const uint8_t *lte_v = qmi_tlv_find(tlvs, len, 0x21, &l);
	if (lte_v && l >= 1)
		st->lte_voice_support = (lte_v[0] != 0);
	const uint8_t *ims_v = qmi_tlv_find(tlvs, len, 0x29, &l);
	if (ims_v && l >= 1)
		st->ims_voice_support = (ims_v[0] != 0);

	/* TLV 0x19 (LTE Sys Info), 0x18 (WCDMA), 0x17 (GSM): common 8B + LAC(3) + CID(5) + PLMN(7) = 23B */
	static const uint8_t sys_tlvs[] = { 0x19, 0x18, 0x17 };
	for (size_t idx = 0; idx < sizeof(sys_tlvs); idx++) {
		const uint8_t *si = qmi_tlv_find(tlvs, len, sys_tlvs[idx], &l);
		if (!si || l < 8)
			continue;
		if (si[0]) { /* domain_valid */
			uint8_t dom = si[1];
			if (dom == 1 || dom == 3) st->cs_attached = true;
			if (dom == 2 || dom == 3) st->ps_attached = true;
		}
		if (si[4]) /* roam_valid: 0 = off(home), 1 = on(roaming) */
			st->roaming = (si[5] != 0);
		if (l >= 23 && si[16]) { /* net_info_valid: mcc[3], mnc[3] ASCII digits */
			char mcc_b[4] = { 0 }, mnc_b[4] = { 0 };
			int mi = 0, ni = 0;
			for (int k = 0; k < 3; k++) {
				if (isdigit(si[17 + k])) mcc_b[mi++] = (char)si[17 + k];
				if (isdigit(si[20 + k])) mnc_b[ni++] = (char)si[20 + k];
			}
			if (mi == 3 && !st->mcc[0])
				snprintf(st->mcc, sizeof(st->mcc), "%s", mcc_b);
			if (ni >= 2 && !st->mnc[0])
				snprintf(st->mnc, sizeof(st->mnc), "%s", mnc_b);
		}
		break;
	}
}

static void parse_nas_sig_info(struct cellular_state *st, const uint8_t *tlvs, size_t len)
{
	uint16_t l = 0;
	/* TLV 0x17: 5G NR Signal Info (int16 rsrp, int16 snr, int16 rsrq) */
	bool got_nr_rsrp = false;
	const uint8_t *nr = qmi_tlv_find(tlvs, len, 0x17, &l);
	if (nr && l >= 6) {
		int16_t rsrp = (int16_t)rd_le16(nr + 0);
		int16_t snr  = (int16_t)rd_le16(nr + 2);
		int16_t rsrq = (int16_t)rd_le16(nr + 4);
		if (rsrp >= -145 && rsrp <= -40) {
			st->has_rsrp = true;
			st->rsrp_dbm = rsrp;
			got_nr_rsrp = true;
			if (st->reg_state_raw == 1)
				snprintf(st->rat, sizeof(st->rat), "5g_nr");
		}
		if (rsrq >= -30 && rsrq <= 0) {
			st->has_rsrq = true;
			st->rsrq_db = rsrq;
		}
		if (snr >= -200 && snr <= 500) {
			st->has_snr = true;
			st->snr_tenth_db = snr;
		}
	}
	/* TLV 0x14: LTE Signal Info (int8 rssi, int8 rsrq, int16 rsrp, int16 snr) */
	const uint8_t *lte = qmi_tlv_find(tlvs, len, 0x14, &l);
	if (lte && l >= 6) {
		int8_t  rssi = (int8_t)lte[0];
		int8_t  rsrq = (int8_t)lte[1];
		int16_t rsrp = (int16_t)rd_le16(lte + 2);
		int16_t snr  = (int16_t)rd_le16(lte + 4);
		if (rssi >= -120 && rssi <= -25) {
			st->has_rssi = true;
			st->rssi_dbm = rssi;
		}
		if (!got_nr_rsrp && rsrp >= -145 && rsrp <= -40) {
			st->has_rsrp = true;
			st->rsrp_dbm = rsrp;
		}
		if (rsrq >= -30 && rsrq <= 0) {
			st->has_rsrq = true;
			st->rsrq_db = rsrq;
		}
		if (snr >= -200 && snr <= 500) {
			st->has_snr = true;
			st->snr_tenth_db = snr;
		}
		return;
	}
	/* TLV 0x13: WCDMA Signal Info (int8 rssi, int16 ecio) */
	const uint8_t *wcdma = qmi_tlv_find(tlvs, len, 0x13, &l);
	if (wcdma && l >= 1) {
		int8_t rssi = (int8_t)wcdma[0];
		if (rssi >= -120 && rssi <= -25) {
			st->has_rssi = true;
			st->rssi_dbm = rssi;
		}
		return;
	}
	/* TLV 0x12: GSM Signal Info (int8 rssi) */
	const uint8_t *gsm = qmi_tlv_find(tlvs, len, 0x12, &l);
	if (gsm && l >= 1) {
		int8_t rssi = (int8_t)gsm[0];
		if (rssi >= -120 && rssi <= -25) {
			st->has_rssi = true;
			st->rssi_dbm = rssi;
		}
	}
}

int qmi_register_indications(struct qmi_ctx *ctx)
{
	uint8_t req[64], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	uint32_t prev_mask = ctx->ind_reg_mask;

	/* 1. DMS_SET_EVENT_REPORT (0x0001): TLV 0x13 = report_op_mode (1) */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_DMS) && qmi_has_service(ctx, QMI_SVC_DMS)) {
		uint8_t one = 1;
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x13, &one, 1);
		if (qmi_request(ctx, QMI_SVC_DMS, QMI_DMS_SET_EVENT_REPORT,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0)
			ctx->ind_reg_mask |= QMI_IND_MASK_DMS;
	}

	/* 2. UIM_EVENT_REG (0x002e): bit 0 = card status change */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_UIM) && qmi_has_service(ctx, QMI_SVC_UIM)) {
		uint8_t mask[4];
		wr_le32(mask, 0x00000001u);
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, mask, 4);
		if (qmi_request(ctx, QMI_SVC_UIM, QMI_UIM_EVENT_REG,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0)
			ctx->ind_reg_mask |= QMI_IND_MASK_UIM;
	}

	/* 3. NAS_CONFIG_SIG_INFO (0x0050) + NAS_INDICATION_REGISTER (0x0003) */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_NAS) && qmi_has_service(ctx, QMI_SVC_NAS)) {
		/* TLV 0x13: LTE RSRP thresholds (uint8 len=4, int16[4]) */
		uint8_t lte_th[1 + 8];
		lte_th[0] = 4;
		wr_le16(lte_th + 1, (uint16_t)(int16_t)-122);
		wr_le16(lte_th + 3, (uint16_t)(int16_t)-105);
		wr_le16(lte_th + 5, (uint16_t)(int16_t)-95);
		wr_le16(lte_th + 7, (uint16_t)(int16_t)-85);
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x13, lte_th, sizeof(lte_th));
		(void)qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_CONFIG_SIG_INFO,
				  req, req_len, rsp, sizeof(rsp), &rsp_len, 1000);

		/* serving_system(0x13), sys_info(0x18), sig_info(0x19), err_rate(0x1a), embms(0x1f), net_reject(0x21) */
		uint8_t one = 1;
		uint8_t rej_cfg[2] = { 1, 0 }; /* enable=1, suppress_sys_info=0 */
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x13, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x18, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x19, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x1a, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x1f, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x21, rej_cfg, sizeof(rej_cfg));
		if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_INDICATION_REGISTER,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			ctx->ind_reg_mask |= QMI_IND_MASK_NAS;
		} else {
			req_len = 0;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x13, &one, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x18, &one, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x19, &one, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x1a, &one, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x1f, &one, 1);
			if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_INDICATION_REGISTER,
					req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0)
				ctx->ind_reg_mask |= QMI_IND_MASK_NAS;
		}
	}

	/* 4. WDS_SET_EVENT_REPORT (0x0001): TLV 0x15 = dormancy status */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_WDS) && qmi_has_service(ctx, QMI_SVC_WDS)) {
		uint8_t one = 1;
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x15, &one, 1);
		if (qmi_request(ctx, QMI_SVC_WDS, QMI_WDS_SET_EVENT_REPORT,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0)
			ctx->ind_reg_mask |= QMI_IND_MASK_WDS;
	}

	/* 5. VOICE_INDICATION_REGISTER (0x0003): DTMF(0x10), call_notif(0x13), AOC(0x1a) */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_VOICE) && qmi_has_service(ctx, QMI_SVC_VOICE)) {
		uint8_t one = 1;
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x13, &one, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x1a, &one, 1);
		if (qmi_request(ctx, QMI_SVC_VOICE, QMI_VOICE_INDICATION_REGISTER,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1000) == 0)
			ctx->ind_reg_mask |= QMI_IND_MASK_VOICE;
	}

	/* 6. WMS_SET_PRIMARY_CLIENT (0x0044) + WMS_SET_EVENT_REPORT (0x0001) + WMS_SET_ROUTES (0x0032) */
	if (!(ctx->ind_reg_mask & QMI_IND_MASK_WMS) && qmi_has_service(ctx, QMI_SVC_WMS)) {
		uint8_t one = 1;
		/* Claim primary WMS client so SDX55M delivers MT SMS immediately to us */
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &one, 1);
		(void)qmi_request(ctx, QMI_SVC_WMS, 0x0044u, req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);

		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &one, 1); /* new_mt_message_indicator=1 */
		if (qmi_request(ctx, QMI_SVC_WMS, 0x0001u,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 1500) == 0) {
			ctx->ind_reg_mask |= QMI_IND_MASK_WMS;
			/* WMS_SET_ROUTES (0x0032): 0x00=DISCARD, 0x01=STORE_AND_NOTIFY, 0x02=TRANSFER_ONLY, 0x03=TRANSFER_AND_ACK */
			/* Use 0x03 (TRANSFER_AND_ACK) with storage=0xFF (NONE); fallback to 0x02 (TRANSFER_ONLY) */
			static const uint8_t cls[5] = { 0, 1, 2, 3, 4 }; /* Class 0, 1, 2, 3, None */
			static const uint8_t actions[2] = { 0x03u, 0x02u };
			for (int ai = 0; ai < 2; ai++) {
				uint8_t rbuf[2 + 5 * 4];
				rbuf[0] = 5; rbuf[1] = 0;
				for (int ri = 0; ri < 5; ri++) {
					rbuf[2 + ri*4 + 0] = 0x00; /* POINT_TO_POINT */
					rbuf[2 + ri*4 + 1] = cls[ri];
					rbuf[2 + ri*4 + 2] = 0xffu; /* STORAGE_TYPE_NONE */
					rbuf[2 + ri*4 + 3] = actions[ai];
				}
				uint8_t rreq[48]; size_t rreq_len = 0;
				qmi_tlv_put(rreq, sizeof(rreq), &rreq_len, 0x01, rbuf, sizeof(rbuf));
				uint8_t tr = 0x01; /* transfer_status_report = 1 (transfer) */
				qmi_tlv_put(rreq, sizeof(rreq), &rreq_len, 0x10, &tr, 1);
				uint16_t qerr = 0;
				if (qmi_request(ctx, QMI_SVC_WMS, 0x0032u, rreq, rreq_len, rsp, sizeof(rsp), &rsp_len, 1500) == 0 &&
				    qmi_check_result(rsp, rsp_len, &qerr) == 0) {
					break;
				}
			}
			(void)qmi_wms_query_smsc(ctx, ctx->smsc_address, sizeof(ctx->smsc_address));
			ctx->wms_pending_drain = true; /* drain any stored SMS in NV/UIM */
		}
	}

	return (int)(ctx->ind_reg_mask & ~prev_mask);
}

static void refresh_servers_snapshot(const struct qmi_ctx *ctx, struct cellular_state *st)
{
	st->servers_count = 0;
	for (int i = 0; i < QMI_MAX_SERVERS; i++) {
		if (!ctx->servers[i].valid)
			continue;
		bool dup = false;
		for (uint32_t j = 0; j < st->servers_count; j++) {
			if (st->servers_list[j] == ctx->servers[i].service) {
				dup = true;
				break;
			}
		}
		if (!dup && st->servers_count < QMI_MAX_SERVERS)
			st->servers_list[st->servers_count++] = ctx->servers[i].service;
	}
}

static void poll_dms_operating_mode(struct qmi_ctx *ctx, struct cellular_state *st)
{
	uint8_t rsp[256];
	size_t rsp_len = 0;
	if (!qmi_has_service(ctx, QMI_SVC_DMS))
		return;
	if (qmi_request(ctx, QMI_SVC_DMS, QMI_DMS_GET_OPERATING_MODE,
			NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
	    qmi_check_result(rsp, rsp_len, NULL) == 0) {
		uint16_t ml = 0;
		const uint8_t *mv = qmi_tlv_find(rsp, rsp_len, 0x01, &ml);
		if (mv && ml >= 1) {
			st->dms_mode_raw = mv[0];
			snprintf(st->radio_mode, sizeof(st->radio_mode), "%s", dms_mode_str(mv[0]));
		}
		uint16_t ol = 0;
		const uint8_t *ov = qmi_tlv_find(rsp, rsp_len, 0x10, &ol);
		if (ov && ol >= 2) {
			st->has_dms_offline_reason = true;
			st->dms_offline_reason = rd_le16(ov);
		} else {
			st->has_dms_offline_reason = false;
			st->dms_offline_reason = 0;
		}
		uint16_t hl = 0;
		const uint8_t *hv = qmi_tlv_find(rsp, rsp_len, 0x11, &hl);
		st->dms_hw_restricted = (hv && hl >= 1 && hv[0] != 0);
	}
}

/*
 * Privacy-safe IMEI presence check (QMI_DMS_GET_DEVICE_SERIAL_NUMBERS = 0x0025):
 * Inspects TLV 0x11 in stack RAM ONLY for >=14 bytes with at least one non-zero digit,
 * sets boolean st->imei_present, and immediately wipes the buffer.
 * NEVER logs, prints, copies, or serializes any serial/IMEI byte.
 */
static void poll_dms_imei_present(struct qmi_ctx *ctx, struct cellular_state *st)
{
	uint8_t srsp[256];
	size_t srsp_len = 0;
	wipe_sensitive(srsp, sizeof(srsp));
	if (!qmi_has_service(ctx, QMI_SVC_DMS))
		return;
	if (qmi_request(ctx, QMI_SVC_DMS, QMI_DMS_GET_DEVICE_SERIAL_NUMBERS,
			NULL, 0, srsp, sizeof(srsp), &srsp_len, 1000) == 0 &&
	    qmi_check_result(srsp, srsp_len, NULL) == 0) {
		static const uint8_t serial_tlvs[] = { 0x11, 0x12, 0x10 };
		bool has_nonzero = false;
		for (size_t t = 0; t < sizeof(serial_tlvs) && !has_nonzero; t++) {
			uint16_t ilen = 0;
			const uint8_t *iv = qmi_tlv_find(srsp, srsp_len, serial_tlvs[t], &ilen);
			if (iv && ilen >= 8) {
				for (uint16_t i = 0; i < ilen; i++) {
					if (iv[i] >= '1' && iv[i] <= '9') {
						has_nonzero = true;
						break;
					}
				}
			}
		}
		st->imei_present = has_nonzero;
		/* Keep re-checking across DMS shutting_down/NV-restore until online & valid */
		ctx->imei_checked = has_nonzero;
	}
	wipe_sensitive(srsp, sizeof(srsp));
}

/*
 * Configure multi-RAT GSM|WCDMA|LTE + CS_PS + VOICE_CENTRIC + CS_PREFERRED
 * (with POWER_CYCLE duration so NV is never permanently mutated) once DMS
 * enters ONLINE, and trigger one automatic network registration if needed.
 * Since HLOS has no IMS/VoLTE RTP stack yet, CS_PREFERRED (2) directs MPSS to
 * use CS / CSFB immediately for incoming paging and outgoing QMI_VOICE_DIAL_CALL.
 */
static void configure_nas_selection_and_reg(struct qmi_ctx *ctx, struct cellular_state *st)
{
	if (!qmi_has_service(ctx, QMI_SVC_NAS) || st->dms_mode_raw != 0)
		return;

	if (!ctx->nas_pref_configured) {
		uint8_t req[64], rsp[128];
		size_t req_len = 0, rsp_len = 0;
		uint16_t mpref = ctx->rat_mode_pref ? ctx->rat_mode_pref : 0x005cu; /* GSM+WCDMA+LTE+NR5G */
		uint8_t change_dur = 0x00u;	/* QMI_NAS_CHANGE_DURATION_POWER_CYCLE */
		uint8_t mode_pref[2];
		uint8_t roam_pref[2];
		uint8_t srv_dom[4];
		uint8_t usage_pref[4];
		uint8_t voice_dom[4];

		wr_le16(mode_pref, mpref);	/* default: GSM(0x04)|WCDMA(0x08)|LTE(0x10) */
		wr_le16(roam_pref, 0x00ffu);	/* ANY */
		wr_le32(srv_dom, 2u);		/* QMI_NAS_SERVICE_DOMAIN_PREFERENCE_CS_PS */
		wr_le32(usage_pref, 1u);	/* QMI_NAS_USAGE_PREFERENCE_VOICE_CENTRIC */
		wr_le32(voice_dom, 3u);		/* QMI_NAS_VOICE_DOMAIN_PREFERENCE_PS_PREFERRED (VoLTE + CSFB) */

		qmi_tlv_put(req, sizeof(req), &req_len, 0x11, mode_pref, 2);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x14, roam_pref, 2);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x17, &change_dur, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x18, srv_dom, 4);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x21, usage_pref, 4);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x23, voice_dom, 4);

		if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_SET_SYSTEM_SELECTION_PREFERENCE,
				req, req_len, rsp, sizeof(rsp), &rsp_len, 2000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			ctx->nas_pref_configured = true;
		} else {
			/* Fallback split if firmware rejects combined voice-domain + RAT TLVs */
			req_len = 0;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x11, mode_pref, 2);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x14, roam_pref, 2);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x17, &change_dur, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x18, srv_dom, 4);
			(void)qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_SET_SYSTEM_SELECTION_PREFERENCE,
					  req, req_len, rsp, sizeof(rsp), &rsp_len, 2000);
			req_len = 0;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x17, &change_dur, 1);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x21, usage_pref, 4);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x23, voice_dom, 4);
			(void)qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_SET_SYSTEM_SELECTION_PREFERENCE,
					  req, req_len, rsp, sizeof(rsp), &rsp_len, 2000);
			ctx->nas_pref_configured = true;
		}
	}

	if (ctx->nas_pref_configured && !ctx->nas_auto_reg_attempted &&
	    (st->reg_state_raw == 3 || st->reg_state_raw == 0)) {
		ctx->nas_auto_reg_attempted = true;
		uint8_t req[16], rsp[128];
		size_t req_len = 0, rsp_len = 0;
		uint8_t reg_auto = 1; /* AUTOMATIC */
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &reg_auto, 1);
		(void)qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_INITIATE_NETWORK_REGISTER,
				  req, req_len, rsp, sizeof(rsp), &rsp_len, 2500);
	}
}

/* ---- QMI_SVC_VOICE (0x09) Call Control & Shared ADSP State ---- */

const char *qmi_voice_state_str(uint8_t state)
{
	switch (state) {
	case 0x00: return "idle";
	case QMI_VOICE_CALL_STATE_ORIGINATING:    return "originating";
	case QMI_VOICE_CALL_STATE_INCOMING:       return "incoming";
	case QMI_VOICE_CALL_STATE_CONVERSATION:   return "conversation";
	case QMI_VOICE_CALL_STATE_CC_IN_PROGRESS: return "cc_in_progress";
	case QMI_VOICE_CALL_STATE_ALERTING:       return "alerting";
	case QMI_VOICE_CALL_STATE_HOLD:           return "hold";
	case QMI_VOICE_CALL_STATE_WAITING:        return "waiting";
	case QMI_VOICE_CALL_STATE_DISCONNECTING:  return "disconnecting";
	case QMI_VOICE_CALL_STATE_END:            return "end";
	case QMI_VOICE_CALL_STATE_SETUP:          return "setup";
	case QMI_VOICE_CALL_STATE_PRE_ALERTING:   return "pre_alerting";
	default:                                  return "unknown";
	}
}

void hot_voice_write_shm(uint32_t active, uint32_t call_state, uint32_t call_mode)
{
	static bool s_inited;
	static struct hot_voice_call_shm s_last;
	struct hot_voice_call_shm shm = {
		.magic = HOT_VOICE_CALL_STATE_MAGIC,
		.active = active ? 1u : 0u,
		.call_state = call_state,
		.call_mode = call_mode,
	};
	if (s_inited && memcmp(&s_last, &shm, sizeof(shm)) == 0)
		return;

	char tmp[96];
	snprintf(tmp, sizeof(tmp), "%s.tmp.%d", HOT_VOICE_CALL_STATE_PATH, (int)getpid());
	int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	(void)fchmod(fd, 0666);
	ssize_t nw = write(fd, &shm, sizeof(shm));
	close(fd);
	if (nw == (ssize_t)sizeof(shm) && rename(tmp, HOT_VOICE_CALL_STATE_PATH) == 0) {
		(void)chmod(HOT_VOICE_CALL_STATE_PATH, 0666);
		s_last = shm;
		s_inited = true;
	} else {
		(void)unlink(tmp);
	}
}

static bool voice_num_hdr_matches(const uint8_t *rv, size_t rl, uint8_t n_inst, size_t hdr_sz)
{
	size_t off = 1;
	for (uint8_t i = 0; i < n_inst; i++) {
		if (off + hdr_sz > rl)
			return false;
		uint8_t nlen = rv[off + hdr_sz - 1];
		if (off + hdr_sz + nlen > rl)
			return false;
		off += hdr_sz + nlen;
	}
	return off == rl;
}

static void sanitize_ram_number(char *dst, size_t cap, const uint8_t *src, size_t slen)
{
	wipe_sensitive(dst, cap);
	if (!cap)
		return;
	size_t o = 0;
	for (size_t i = 0; i < slen && o + 1 < cap; i++) {
		char c = (char)src[i];
		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#' || c == ',' || c == ';')
			dst[o++] = c;
	}
	dst[o] = '\0';
}

static void parse_voice_call_tlvs(struct qmi_ctx *ctx, struct cellular_state *st,
				  const uint8_t *tlvs, size_t len, bool is_ind)
{
	struct qmi_voice_call parsed[QMI_MAX_VOICE_CALLS];
	size_t parsed_count = 0;
	wipe_sensitive(parsed, sizeof(parsed));

	uint8_t info_tag = is_ind ? 0x01u : 0x10u;
	uint8_t num_tag  = is_ind ? 0x10u : 0x11u;
	uint8_t end_tag  = is_ind ? 0x14u : 0x15u;

	uint16_t cl = 0;
	const uint8_t *cv = qmi_tlv_find(tlvs, len, info_tag, &cl);
	if (cv && cl >= 1) {
		uint8_t num_calls = cv[0];
		if (num_calls > 0 && cl > 1 && ((cl - 1) % num_calls) == 0) {
			size_t stride = (cl - 1) / num_calls;
			if (stride >= 7) {
				for (uint8_t i = 0; i < num_calls && parsed_count < QMI_MAX_VOICE_CALLS; i++) {
					const uint8_t *e = cv + 1 + (size_t)i * stride;
					struct qmi_voice_call *c = &parsed[parsed_count++];
					c->present = true;
					c->call_id = e[0];
					c->state = e[1];
					c->call_type = e[2];
					c->direction = e[3];
					c->mode = e[4];
					c->is_mpty = e[5];
					c->als = e[6];
					/* Preserve RAM-only remote number across indications for same call_id */
					for (size_t k = 0; k < ctx->voice_call_count; k++) {
						if (ctx->voice_calls[k].present &&
						    ctx->voice_calls[k].call_id == c->call_id &&
						    ctx->voice_calls[k].number[0]) {
							c->num_pi = ctx->voice_calls[k].num_pi;
							memcpy(c->number, ctx->voice_calls[k].number, sizeof(c->number));
							break;
						}
					}
				}
			}
		}
	}

	/* Remote Party Number TLV (RAM ONLY — never logged or written to disk) */
	uint16_t rl = 0;
	const uint8_t *rv = qmi_tlv_find(tlvs, len, num_tag, &rl);
	if (rv && rl >= 1 && rv[0] > 0) {
		uint8_t n_inst = rv[0];
		/* QMI VOICE v02 uses 3B header {id, pi, len}; v01/some builds use 4B {id, pi, si, len} */
		size_t hdr_sz = 3;
		if (!voice_num_hdr_matches(rv, rl, n_inst, 3) &&
		    voice_num_hdr_matches(rv, rl, n_inst, 4))
			hdr_sz = 4;

		size_t off = 1;
		for (uint8_t i = 0; i < n_inst; i++) {
			if (off + hdr_sz > rl)
				break;
			uint8_t cid = rv[off + 0];
			uint8_t pi  = rv[off + 1];
			uint8_t nlen = rv[off + hdr_sz - 1];
			if (off + hdr_sz + nlen > rl)
				break;
			const uint8_t *nptr = rv + off + hdr_sz;
			for (size_t k = 0; k < parsed_count; k++) {
				if (parsed[k].call_id == cid) {
					parsed[k].num_pi = pi;
					if (nlen > 0 && pi != 1 && pi != 2)
						sanitize_ram_number(parsed[k].number, sizeof(parsed[k].number),
								    nptr, nlen);
					break;
				}
			}
			off += hdr_sz + nlen;
		}
	}

	/* Call End Reason TLV: uint8 n_inst, repeating { uint8 call_id, uint16 reason_le } */
	uint16_t el = 0;
	const uint8_t *ev = qmi_tlv_find(tlvs, len, end_tag, &el);
	if (ev && el >= 1) {
		uint8_t n_er = ev[0];
		for (uint8_t i = 0; i < n_er && (size_t)(1 + (i + 1) * 3) <= el; i++) {
			uint8_t cid = ev[1 + (size_t)i * 3];
			uint16_t reason = rd_le16(ev + 1 + (size_t)i * 3 + 1);
			for (size_t k = 0; k < parsed_count; k++) {
				if (parsed[k].call_id == cid)
					parsed[k].end_reason = reason;
			}
			if (st)
				st->last_call_end_reason = reason;
		}
	}

	uint32_t act = 0;
	uint32_t shm_active = 0;
	uint32_t shm_state = 0;
	uint32_t shm_mode = 0;
	for (size_t k = 0; k < parsed_count; k++) {
		uint8_t s = parsed[k].state;
		if (s != 0 && s != QMI_VOICE_CALL_STATE_END) {
			act++;
			if (!shm_state || s == QMI_VOICE_CALL_STATE_CONVERSATION ||
			    s == QMI_VOICE_CALL_STATE_ORIGINATING || s == QMI_VOICE_CALL_STATE_ALERTING) {
				shm_state = s;
				shm_mode = parsed[k].mode;
			}
			if (s == QMI_VOICE_CALL_STATE_ORIGINATING ||
			    s == QMI_VOICE_CALL_STATE_ALERTING ||
			    s == QMI_VOICE_CALL_STATE_PRE_ALERTING ||
			    s == QMI_VOICE_CALL_STATE_CC_IN_PROGRESS ||
			    s == QMI_VOICE_CALL_STATE_CONVERSATION ||
			    s == QMI_VOICE_CALL_STATE_HOLD)
				shm_active = 1;
		} else if (s == QMI_VOICE_CALL_STATE_END && !shm_state) {
			shm_state = QMI_VOICE_CALL_STATE_END;
			shm_mode = parsed[k].mode;
		}
	}

	if (st) {
		st->voice_svc_ready = qmi_has_service(ctx, QMI_SVC_VOICE);
		st->active_calls = act;
		if (act > 0) {
			snprintf(st->last_call_state, sizeof(st->last_call_state),
				 "%s", qmi_voice_state_str((uint8_t)shm_state));
		} else if (parsed_count > 0 || ctx->voice_call_count > 0) {
			snprintf(st->last_call_state, sizeof(st->last_call_state), "end");
		} else if (!st->last_call_state[0]) {
			snprintf(st->last_call_state, sizeof(st->last_call_state), "idle");
		}
	}

	hot_voice_write_shm(shm_active, shm_state, shm_mode);

	bool should_notify = is_ind || parsed_count > 0 || ctx->voice_call_count > 0;
	if (ctx->on_voice_calls_changed && should_notify)
		ctx->on_voice_calls_changed(ctx, parsed, parsed_count, ctx->voice_user);

	/* Keep only live (non-END) calls in ctx->voice_calls; wipe ended call numbers */
	wipe_sensitive(ctx->voice_calls, sizeof(ctx->voice_calls));
	ctx->voice_call_count = 0;
	for (size_t k = 0; k < parsed_count; k++) {
		if (parsed[k].state != 0 && parsed[k].state != QMI_VOICE_CALL_STATE_END &&
		    ctx->voice_call_count < QMI_MAX_VOICE_CALLS) {
			ctx->voice_calls[ctx->voice_call_count++] = parsed[k];
		}
	}
	wipe_sensitive(parsed, sizeof(parsed));
}

int qmi_voice_query_calls(struct qmi_cellular *qc, struct cellular_state *st)
{
	if (!qc || !qmi_has_service(qc, QMI_SVC_VOICE)) {
		if (st)
			st->voice_svc_ready = false;
		return -ENOENT;
	}
	if (st)
		st->voice_svc_ready = true;
	uint8_t rsp[1024];
	size_t rsp_len = 0;
	wipe_sensitive(rsp, sizeof(rsp));
	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_GET_ALL_CALL_INFO,
			     NULL, 0, rsp, sizeof(rsp), &rsp_len, 1500);
	if (rc == 0 && qmi_check_result(rsp, rsp_len, NULL) == 0) {
		parse_voice_call_tlvs(qc, st, rsp, rsp_len, false);
		wipe_sensitive(rsp, sizeof(rsp));
		return 0;
	}
	wipe_sensitive(rsp, sizeof(rsp));
	return rc < 0 ? rc : -1;
}

int qmi_voice_dial(struct qmi_cellular *qc, const char *number, bool emergency, uint8_t *out_call_id)
{
	if (out_call_id)
		*out_call_id = 0;
	if (!qc || !number || !qmi_has_service(qc, QMI_SVC_VOICE))
		return -ENOENT;

	char clean[64];
	size_t clen = 0;
	wipe_sensitive(clean, sizeof(clean));
	for (size_t i = 0; number[i] && clen + 1 < sizeof(clean); i++) {
		char c = number[i];
		if (c == ' ' || c == '-' || c == '(' || c == ')' || c == '.')
			continue;
		if ((c >= '0' && c <= '9') || c == '+' || c == '*' || c == '#' || c == ',' || c == ';')
			clean[clen++] = c;
	}
	if (clen == 0) {
		wipe_sensitive(clean, sizeof(clean));
		return -EINVAL;
	}

	uint8_t req[96], rsp[256];
	size_t req_len = 0, rsp_len = 0;
	wipe_sensitive(req, sizeof(req));
	wipe_sensitive(rsp, sizeof(rsp));

	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, clean, (uint16_t)clen);
	if (emergency) {
		uint8_t ctype = 0x09u; /* QMI_VOICE_CALL_TYPE_EMERGENCY */
		qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &ctype, 1);
	}

	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_DIAL_CALL,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 5000);
	wipe_sensitive(req, sizeof(req));
	if (rc < 0) {
		wipe_sensitive(clean, sizeof(clean));
		wipe_sensitive(rsp, sizeof(rsp));
		return rc;
	}
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0) {
		wipe_sensitive(clean, sizeof(clean));
		wipe_sensitive(rsp, sizeof(rsp));
		return -(int)(qerr ? qerr : 1);
	}
	uint8_t cid = 0;
	uint16_t idl = 0;
	const uint8_t *idv = qmi_tlv_find(rsp, rsp_len, 0x10, &idl);
	if (idv && idl >= 1)
		cid = idv[0];
	if (out_call_id)
		*out_call_id = cid;

	/* Seed RAM-only call entry until first 0x002E indication arrives */
	if (cid != 0 && qc->voice_call_count < QMI_MAX_VOICE_CALLS) {
		bool exists = false;
		for (size_t k = 0; k < qc->voice_call_count; k++) {
			if (qc->voice_calls[k].call_id == cid) {
				exists = true;
				break;
			}
		}
		if (!exists) {
			struct qmi_voice_call *vc = &qc->voice_calls[qc->voice_call_count++];
			memset(vc, 0, sizeof(*vc));
			vc->present = true;
			vc->call_id = cid;
			vc->state = QMI_VOICE_CALL_STATE_ORIGINATING;
			vc->call_type = emergency ? 0x09u : 0x00u;
			vc->direction = 0x01u;
			snprintf(vc->number, sizeof(vc->number), "%s", clean);
		}
	}
	wipe_sensitive(clean, sizeof(clean));
	wipe_sensitive(rsp, sizeof(rsp));
	hot_voice_write_shm(1, QMI_VOICE_CALL_STATE_ORIGINATING, 4);
	return 0;
}

int qmi_voice_answer(struct qmi_cellular *qc, uint8_t call_id)
{
	if (!qc || !qmi_has_service(qc, QMI_SVC_VOICE))
		return -ENOENT;
	if (call_id == 0) {
		for (size_t k = 0; k < qc->voice_call_count; k++) {
			uint8_t s = qc->voice_calls[k].state;
			if (s == QMI_VOICE_CALL_STATE_INCOMING ||
			    s == QMI_VOICE_CALL_STATE_WAITING ||
			    s == QMI_VOICE_CALL_STATE_SETUP) {
				call_id = qc->voice_calls[k].call_id;
				break;
			}
		}
		if (call_id == 0 && qc->voice_call_count > 0)
			call_id = qc->voice_calls[0].call_id;
		if (call_id == 0)
			call_id = 1;
	}
	uint8_t req[16], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &call_id, 1);
	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_ANSWER_CALL,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 3000);
	if (rc < 0)
		return rc;
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0)
		return -(int)(qerr ? qerr : 1);
	hot_voice_write_shm(1, QMI_VOICE_CALL_STATE_CONVERSATION, 4);
	return 0;
}

int qmi_voice_manage(struct qmi_cellular *qc, uint8_t sups_type, uint8_t call_id)
{
	if (!qc || !qmi_has_service(qc, QMI_SVC_VOICE))
		return -ENOENT;
	uint8_t req[16], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &sups_type, 1);
	if (call_id != 0)
		qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &call_id, 1);
	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_MANAGE_CALLS,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 3000);
	if (rc < 0)
		return rc;
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0)
		return -(int)(qerr ? qerr : 1);
	return 0;
}

int qmi_voice_end(struct qmi_cellular *qc, uint8_t call_id)
{
	if (!qc || !qmi_has_service(qc, QMI_SVC_VOICE))
		return -ENOENT;
	if (call_id == 0) {
		if (qc->voice_call_count == 1) {
			call_id = qc->voice_calls[0].call_id;
		} else if (qc->voice_call_count > 1) {
			return qmi_voice_manage(qc, 0x08u, 0); /* RELEASE_SPECIFIED / END_ALL */
		} else {
			if (qmi_voice_manage(qc, 0x08u, 0) == 0)
				return 0;
			call_id = 1;
		}
	}
	uint8_t req[16], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &call_id, 1);
	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_END_CALL,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 3000);
	if (rc < 0)
		return rc;
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0) {
		/*
		 * 3GPP CSFB incoming/waiting calls return QMI_ERR_INCOMPATIBLE_STATE (0x005a)
		 * on QMI_VOICE_END_CALL; reject via QMI_VOICE_MANAGE_CALLS UDUB (0x01) / END_ALL (0x08).
		 */
		if (qmi_voice_manage(qc, 0x01u, 0) == 0)
			return 0;
		if (qmi_voice_manage(qc, 0x08u, 0) == 0)
			return 0;
		return -(int)(qerr ? qerr : 1);
	}
	return 0;
}

int qmi_voice_dtmf(struct qmi_cellular *qc, uint8_t call_id, char digit, bool start)
{
	if (!qc || !qmi_has_service(qc, QMI_SVC_VOICE))
		return -ENOENT;
	if (call_id == 0)
		call_id = qc->voice_call_count > 0 ? qc->voice_calls[0].call_id : 0xffu;

	uint8_t req[16], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	wipe_sensitive(req, sizeof(req));
	wipe_sensitive(rsp, sizeof(rsp));

	if (start) {
		uint8_t cont[2] = { call_id, (uint8_t)digit };
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, cont, sizeof(cont));
		int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_START_CONT_DTMF,
				     req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);
		wipe_sensitive(cont, sizeof(cont));
		wipe_sensitive(req, sizeof(req));
		if (rc == 0 && qmi_check_result(rsp, rsp_len, NULL) == 0) {
			wipe_sensitive(rsp, sizeof(rsp));
			return 0;
		}
		/* Fallback to Burst DTMF (0x0028: { call_id, len=1, digit }) */
		uint8_t burst[3] = { call_id, 1, (uint8_t)digit };
		req_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, burst, sizeof(burst));
		rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_BURST_DTMF,
				 req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);
		wipe_sensitive(burst, sizeof(burst));
		wipe_sensitive(req, sizeof(req));
		uint16_t qerr = 0;
		int chk = (rc == 0) ? qmi_check_result(rsp, rsp_len, &qerr) : rc;
		wipe_sensitive(rsp, sizeof(rsp));
		return chk == 0 ? 0 : -(int)(qerr ? qerr : 1);
	}

	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &call_id, 1);
	int rc = qmi_request(qc, QMI_SVC_VOICE, QMI_VOICE_STOP_CONT_DTMF,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);
	wipe_sensitive(req, sizeof(req));
	uint16_t qerr = 0;
	int chk = (rc == 0) ? qmi_check_result(rsp, rsp_len, &qerr) : rc;
	wipe_sensitive(rsp, sizeof(rsp));
	return chk == 0 ? 0 : -(int)(qerr ? qerr : 1);
}

int qmi_poll_fast(struct qmi_ctx *ctx, struct cellular_state *st)
{
	uint8_t rsp[1024];
	size_t rsp_len = 0;

	st->qrtr_connected = (ctx->fd >= 0);
	refresh_servers_snapshot(ctx, st);
	st->voice_svc_ready = qmi_has_service(ctx, QMI_SVC_VOICE);

	if (st->dms_mode_raw != 0)
		poll_dms_operating_mode(ctx, st);
	if (!ctx->imei_checked && qmi_has_service(ctx, QMI_SVC_DMS))
		poll_dms_imei_present(ctx, st);

	if (qmi_has_service(ctx, QMI_SVC_NAS)) {
		if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_GET_SERVING_SYSTEM,
				NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			parse_nas_serving(st, rsp, rsp_len);
		}
		if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_GET_SYS_INFO,
				NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			parse_nas_sys_info(st, rsp, rsp_len);
		}
		if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_GET_SIG_INFO,
				NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			parse_nas_sig_info(st, rsp, rsp_len);
		}
		configure_nas_selection_and_reg(ctx, st);
	}

	if (st->voice_svc_ready && !ctx->voice_initial_queried) {
		ctx->voice_initial_queried = true;
		(void)qmi_voice_query_calls(ctx, st);
	}

	cellular_recompute_derived(st);
	return 0;
}

int qmi_poll_all(struct qmi_ctx *ctx, struct cellular_state *st, bool include_static)
{
	uint8_t rsp[1024];
	size_t rsp_len = 0;

	st->qrtr_connected = (ctx->fd >= 0);
	refresh_servers_snapshot(ctx, st);
	st->voice_svc_ready = qmi_has_service(ctx, QMI_SVC_VOICE);

	/* 1. QMI_DMS: operating mode + privacy-safe imei_present + firmware rev */
	if (qmi_has_service(ctx, QMI_SVC_DMS)) {
		poll_dms_operating_mode(ctx, st);
		if (include_static || !ctx->imei_checked)
			poll_dms_imei_present(ctx, st);
		if (include_static && !st->modem_rev[0]) {
			if (qmi_request(ctx, QMI_SVC_DMS, QMI_DMS_GET_DEVICE_REV_ID,
					NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
			    qmi_check_result(rsp, rsp_len, NULL) == 0) {
				uint16_t rl = 0;
				const uint8_t *rv = qmi_tlv_find(rsp, rsp_len, 0x01, &rl);
				if (rv && rl > 0)
					copy_clean_ascii(st->modem_rev, sizeof(st->modem_rev), rv, rl);
			}
		}
	}

	/* 2. QMI_UIM: card status + auto-provision GW session if needed + EF_SPN */
	if (qmi_has_service(ctx, QMI_SVC_UIM)) {
		uint8_t aid[32] = { 0 };
		uint8_t aid_len = 0, app_type = 0;
		int slot_idx = -1;
		if (qmi_request(ctx, QMI_SVC_UIM, QMI_UIM_GET_CARD_STATUS,
				NULL, 0, rsp, sizeof(rsp), &rsp_len, 1200) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			uint16_t cl = 0;
			const uint8_t *cv = qmi_tlv_find(rsp, rsp_len, 0x10, &cl);
			if (cv && cl > 0) {
				parse_uim_card_status(ctx, st, cv, cl, aid, &aid_len, &slot_idx, &app_type);
			}
		}
		/* Auto-bind Primary GW Provisioning Session on dual-SIM MPSS if SIM is unlocked & unprovisioned */
		if (st->sim_present && !st->gw_provisioned && !ctx->provision_attempted &&
		    slot_idx >= 0 && aid_len > 0 &&
		    strcmp(st->app_state, "pin1_req") != 0 &&
		    strcmp(st->app_state, "puk1_req") != 0) {
			ctx->provision_attempted = true;
			uint8_t preq[64], prsp[128];
			size_t preq_len = 0, prsp_len = 0;
			uint8_t sc[2] = { 0x00, 0x01 }; /* PRI_GW_PROV, activate=1 */
			uint8_t ai[34];
			ai[0] = (uint8_t)(slot_idx + 1); /* 1-based slot ID */
			ai[1] = aid_len;
			memcpy(ai + 2, aid, aid_len);
			qmi_tlv_put(preq, sizeof(preq), &preq_len, 0x01, sc, 2);
			qmi_tlv_put(preq, sizeof(preq), &preq_len, 0x10, ai, (uint16_t)(2 + aid_len));
			if (qmi_request(ctx, QMI_SVC_UIM, QMI_UIM_CHANGE_PROVISIONING_SESSION,
					preq, preq_len, prsp, sizeof(prsp), &prsp_len, 2000) == 0 &&
			    qmi_check_result(prsp, prsp_len, NULL) == 0) {
				st->gw_provisioned = true;
				/* Re-query card status after provisioning */
				if (qmi_request(ctx, QMI_SVC_UIM, QMI_UIM_GET_CARD_STATUS,
						NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
				    qmi_check_result(rsp, rsp_len, NULL) == 0) {
					uint16_t cl = 0;
					const uint8_t *cv = qmi_tlv_find(rsp, rsp_len, 0x10, &cl);
					if (cv && cl > 0)
						parse_uim_card_status(ctx, st, cv, cl, aid, &aid_len, &slot_idx, &app_type);
				}
			}
		}
		if (st->sim_present && (include_static || !st->spn_name[0]))
			uim_read_spn(ctx, st, slot_idx, app_type, aid, aid_len);
	}

	/* 3. QMI_NAS: home network + serving system + sys info + signal info */
	if (qmi_has_service(ctx, QMI_SVC_NAS)) {
		if (st->sim_present && (include_static || !st->home_name[0])) {
			if (qmi_request(ctx, QMI_SVC_NAS, QMI_NAS_GET_HOME_NETWORK,
					NULL, 0, rsp, sizeof(rsp), &rsp_len, 1000) == 0 &&
			    qmi_check_result(rsp, rsp_len, NULL) == 0) {
				uint16_t hl = 0;
				const uint8_t *hv = qmi_tlv_find(rsp, rsp_len, 0x01, &hl);
				if (hv && hl >= 5) {
					uint16_t mcc = rd_le16(hv);
					uint16_t mnc = rd_le16(hv + 2);
					uint8_t nlen = hv[4];
					if (!st->mcc[0] && mcc >= 100 && mcc <= 999)
						snprintf(st->mcc, sizeof(st->mcc), "%03u", mcc);
					if (!st->mnc[0] && mnc <= 999)
						snprintf(st->mnc, sizeof(st->mnc),
							 mnc >= 100 ? "%03u" : "%02u", mnc);
					if (nlen > 0 && (size_t)(5 + nlen) <= hl)
						copy_clean_ascii(st->home_name, sizeof(st->home_name), hv + 5, nlen);
				}
			}
		}
	}

	/* 4. QMI_VOICE: sync active calls on full poll if service 0x09 is up */
	if (st->voice_svc_ready && (include_static || !ctx->voice_initial_queried)) {
		ctx->voice_initial_queried = true;
		(void)qmi_voice_query_calls(ctx, st);
	}

	return qmi_poll_fast(ctx, st);
}

static void wms_handle_event_ind(struct qmi_ctx *ctx, const uint8_t *tlvs, size_t tlv_len);

bool qmi_apply_indication(struct qmi_ctx *ctx, struct cellular_state *st,
			  uint32_t service, uint16_t msg_id,
			  const uint8_t *tlvs, size_t tlv_len)
{
	bool changed = false;
	if (service == QMI_SVC_DMS && msg_id == QMI_DMS_EVENT_REPORT_IND) {
		uint16_t ml = 0;
		const uint8_t *mv = qmi_tlv_find(tlvs, tlv_len, 0x14, &ml);
		if (mv && ml >= 1) {
			st->dms_mode_raw = mv[0];
			snprintf(st->radio_mode, sizeof(st->radio_mode), "%s", dms_mode_str(mv[0]));
			if (mv[0] == 0)
				st->dms_offline_reason = 0;
			changed = true;
		}
	} else if (service == QMI_SVC_UIM && msg_id == QMI_UIM_STATUS_CHANGE_IND) {
		uint16_t cl = 0;
		const uint8_t *cv = qmi_tlv_find(tlvs, tlv_len, 0x10, &cl);
		if (cv && cl > 0) {
			parse_uim_card_status(ctx, st, cv, cl, NULL, NULL, NULL, NULL);
			if (!st->sim_present) {
				st->spn_name[0] = '\0';
				st->home_name[0] = '\0';
				st->plmn_name[0] = '\0';
				ctx->provision_attempted = false;
			}
			changed = true;
		}
	} else if (service == QMI_SVC_NAS) {
		if (msg_id == QMI_NAS_SERVING_SYSTEM_IND) {
			parse_nas_serving(st, tlvs, tlv_len);
			changed = true;
		} else if (msg_id == QMI_NAS_SYS_INFO_IND) {
			parse_nas_sys_info(st, tlvs, tlv_len);
			changed = true;
		} else if (msg_id == QMI_NAS_SIG_INFO_IND) {
			parse_nas_sig_info(st, tlvs, tlv_len);
			changed = true;
		} else if (msg_id == QMI_NAS_NETWORK_REJECT_IND) {
			uint16_t dl = 0, rl = 0;
			const uint8_t *dv = qmi_tlv_find(tlvs, tlv_len, 0x02, &dl);
			const uint8_t *rv = qmi_tlv_find(tlvs, tlv_len, 0x03, &rl);
			if (dv && dl >= 1)
				st->last_reject_domain = dv[0];
			if (rv && rl >= 1)
				st->last_reject_cause = (rl >= 2) ? rd_le16(rv) : rv[0];
			changed = true;
		}
	} else if (service == QMI_SVC_VOICE && msg_id == QMI_VOICE_ALL_CALL_STATUS_IND) {
		parse_voice_call_tlvs(ctx, st, tlvs, tlv_len, true);
		changed = true;
	} else if (service == QMI_SVC_WMS && msg_id == 0x0001u) {
		wms_handle_event_ind(ctx, tlvs, tlv_len);
	} else if (service == QMI_SVC_WDS && msg_id == QMI_WDS_PKT_SRVC_STATUS_IND) {
		uint16_t l = 0;
		const uint8_t *v = qmi_tlv_find(tlvs, tlv_len, 0x01, &l);
		if (v && l >= 1) {
			st->data_connected = (v[0] == 2);
			changed = true;
		}
	}
	if (changed)
		cellular_recompute_derived(st);
	return changed;
}

/* ---- QMI_SVC_WMS (0x05) SMS Send & Receive (3GPP TS 23.040) ---- */

struct wms_concat_slot {
	bool     used;
	uint16_t ref;
	uint8_t  total;
	uint8_t  got_mask;
	char     sender[64];
	int64_t  ts;
	char     parts[8][512];
};

static struct wms_concat_slot g_wms_concat[8];

static void utf8_append_cp(char *dst, size_t cap, size_t *pos, uint32_t cp)
{
	if (cp < 0x80u) {
		if (*pos + 1 < cap) dst[(*pos)++] = (char)cp;
	} else if (cp < 0x800u) {
		if (*pos + 2 < cap) {
			dst[(*pos)++] = (char)(0xc0u | (cp >> 6));
			dst[(*pos)++] = (char)(0x80u | (cp & 0x3fu));
		}
	} else if (cp < 0x10000u) {
		if (*pos + 3 < cap) {
			dst[(*pos)++] = (char)(0xe0u | (cp >> 12));
			dst[(*pos)++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
			dst[(*pos)++] = (char)(0x80u | (cp & 0x3fu));
		}
	} else if (cp <= 0x10ffffu) {
		if (*pos + 4 < cap) {
			dst[(*pos)++] = (char)(0xf0u | (cp >> 18));
			dst[(*pos)++] = (char)(0x80u | ((cp >> 12) & 0x3fu));
			dst[(*pos)++] = (char)(0x80u | ((cp >> 6) & 0x3fu));
			dst[(*pos)++] = (char)(0x80u | (cp & 0x3fu));
		}
	}
}

static void wms_decode_gsm7(const uint8_t *src, size_t src_len, int skip_septets, int total_septets,
			    char *dst, size_t dst_cap)
{
	size_t out = 0;
	bool esc = false;
	for (int i = skip_septets; i < total_septets; i++) {
		int bit_pos = i * 7;
		size_t byte_pos = (size_t)(bit_pos / 8);
		int bit_off = bit_pos % 8;
		if (byte_pos >= src_len) break;
		uint16_t w = src[byte_pos];
		if (byte_pos + 1 < src_len) w |= ((uint16_t)src[byte_pos + 1] << 8);
		uint8_t c = (uint8_t)((w >> bit_off) & 0x7fu);
		if (esc) {
			esc = false;
			switch (c) {
			case 0x14: utf8_append_cp(dst, dst_cap, &out, '^'); break;
			case 0x28: utf8_append_cp(dst, dst_cap, &out, '{'); break;
			case 0x29: utf8_append_cp(dst, dst_cap, &out, '}'); break;
			case 0x2f: utf8_append_cp(dst, dst_cap, &out, '\\'); break;
			case 0x3c: utf8_append_cp(dst, dst_cap, &out, '['); break;
			case 0x3d: utf8_append_cp(dst, dst_cap, &out, '~'); break;
			case 0x3e: utf8_append_cp(dst, dst_cap, &out, ']'); break;
			case 0x40: utf8_append_cp(dst, dst_cap, &out, '|'); break;
			case 0x65: utf8_append_cp(dst, dst_cap, &out, 0x20ac); break;
			default: break;
			}
			continue;
		}
		if (c == 0x1bu) { esc = true; continue; }
		if (c == 0x00u) utf8_append_cp(dst, dst_cap, &out, '@');
		else if (c == 0x02u) utf8_append_cp(dst, dst_cap, &out, '$');
		else if (c == 0x11u) utf8_append_cp(dst, dst_cap, &out, '_');
		else if (c >= 0x20u || c == '\n' || c == '\r') utf8_append_cp(dst, dst_cap, &out, c);
	}
	dst[out < dst_cap ? out : dst_cap - 1] = '\0';
}

static void wms_handle_deliver_pdu(struct qmi_ctx *ctx, const uint8_t *pdu, size_t len)
{
	if (!ctx || !pdu || len < 12) return;
	size_t o = 0;
	/* QMI WMS_EVENT_REPORT_IND delivers SC-prefixed PDUs on CS (pdu[0]=0 or
	 * pdu[0] in 2..12 with TON/NPI bit7=1 at pdu[1]), whereas IMS / VoLTE
	 * SMS-over-IP delivers raw 3GPP TPDUs starting directly at TP-MTI (e.g.
	 * 0x64 / 0x44 / 0x04 with oa_digits < 0x80 at pdu[1]). */
	if (pdu[0] == 0x00u) {
		o = 1u;
	} else if (pdu[0] >= 2u && pdu[0] <= 12u &&
		   (size_t)(1u + pdu[0] + 4u) < len &&
		   (pdu[1] & 0x80u) == 0x80u) {
		o = 1u + pdu[0];
	}
	if (o + 3u > len) return;

	uint8_t first = pdu[o++];
	if ((first & 0x03u) != 0x00u) return; /* Only SMS-DELIVER */
	bool has_udhi = (first & 0x40u) != 0;

	uint8_t oa_digits = pdu[o++];
	uint8_t oa_ton = pdu[o++];
	size_t oa_bytes = (oa_digits + 1u) / 2u;
	if (o + oa_bytes + 10u > len) return;

	char sender[64];
	memset(sender, 0, sizeof(sender));
	if ((oa_ton & 0x70u) == 0x50u) {
		/* Alphanumeric sender (GSM-7 packed) */
		int nsept = (int)((oa_bytes * 8u) / 7u);
		wms_decode_gsm7(pdu + o, oa_bytes, 0, nsept, sender, sizeof(sender));
		o += oa_bytes;
	} else {
		size_t si = 0;
		if ((oa_ton & 0x70u) == 0x10u && si + 1 < sizeof(sender))
			sender[si++] = '+';
		for (size_t i = 0; i < oa_bytes; i++, o++) {
			uint8_t b = pdu[o];
			uint8_t lo = b & 0x0fu, hi = (b >> 4) & 0x0fu;
			if (lo <= 9 && si + 1 < sizeof(sender)) sender[si++] = (char)('0' + lo);
			if (hi <= 9 && si + 1 < sizeof(sender)) sender[si++] = (char)('0' + hi);
		}
		sender[si] = '\0';
	}
	if (!sender[0]) strcpy(sender, "Unknown");

	(void)pdu[o++]; /* TP-PID */
	uint8_t dcs = pdu[o++];
	const uint8_t *scts = pdu + o;
	o += 7; /* SCTS */
	uint8_t udl = pdu[o++];
	if (o > len) return;

	uint16_t concat_ref = 0;
	uint8_t concat_total = 1, concat_seq = 1;
	size_t ud_data_off = o;
	int skip_septets = 0;

	if (has_udhi && o < len) {
		uint8_t udhl = pdu[o];
		if (o + 1u + udhl <= len) {
			size_t u = o + 1u, uend = o + 1u + udhl;
			while (u + 2 <= uend) {
				uint8_t iei = pdu[u++];
				uint8_t iel = pdu[u++];
				if (u + iel > uend) break;
				if (iei == 0x00u && iel == 3) {
					concat_ref = pdu[u];
					concat_total = pdu[u + 1];
					concat_seq = pdu[u + 2];
				} else if (iei == 0x08u && iel == 4) {
					concat_ref = (uint16_t)((pdu[u] << 8) | pdu[u + 1]);
					concat_total = pdu[u + 2];
					concat_seq = pdu[u + 3];
				}
				u += iel;
			}
			ud_data_off = uend;
			skip_septets = ((udhl + 1) * 8 + 6) / 7;
		}
	}

	char text[1024];
	memset(text, 0, sizeof(text));
	uint8_t coding = (dcs & 0x0cu);
	if ((dcs & 0xf0u) == 0xf0u) coding = (dcs & 0x04u) ? 0x04u : 0x00u;

	if (coding == 0x08u) {
		/* UCS-2 / UTF-16BE */
		size_t out = 0;
		size_t u = ud_data_off;
		size_t uend = o + udl;
		if (uend > len) uend = len;
		while (u + 1 < uend) {
			uint16_t w1 = (uint16_t)((pdu[u] << 8) | pdu[u + 1]);
			u += 2;
			if (w1 >= 0xd800u && w1 <= 0xdbffu && u + 1 < uend) {
				uint16_t w2 = (uint16_t)((pdu[u] << 8) | pdu[u + 1]);
				if (w2 >= 0xdc00u && w2 <= 0xdfffu) {
					u += 2;
					uint32_t cp = 0x10000u + (((uint32_t)(w1 - 0xd800u) << 10) | (uint32_t)(w2 - 0xdc00u));
					utf8_append_cp(text, sizeof(text), &out, cp);
					continue;
				}
			}
			utf8_append_cp(text, sizeof(text), &out, w1);
		}
		text[out < sizeof(text) ? out : sizeof(text) - 1] = '\0';
	} else if (coding == 0x04u) {
		/* 8-bit */
		size_t n = len - ud_data_off;
		if (n >= sizeof(text)) n = sizeof(text) - 1;
		memcpy(text, pdu + ud_data_off, n);
		text[n] = '\0';
	} else {
		/* GSM 7-bit */
		wms_decode_gsm7(pdu + o, len - o, skip_septets, (int)udl, text, sizeof(text));
	}

	/* Deduplicate retransmitted SMS-DELIVER PDUs by (sender, 7B SCTS, concat_ref, concat_seq) */
	{
		static struct {
			bool used;
			char sender[64];
			uint8_t scts[7];
			uint16_t ref;
			uint8_t seq;
		} g_sms_seen[32];
		static unsigned g_sms_seen_idx;
		for (unsigned i = 0; i < 32u; i++) {
			if (g_sms_seen[i].used &&
			    g_sms_seen[i].ref == concat_ref &&
			    g_sms_seen[i].seq == concat_seq &&
			    memcmp(g_sms_seen[i].scts, scts, 7) == 0 &&
			    strcmp(g_sms_seen[i].sender, sender) == 0) {
				return; /* duplicate retransmission */
			}
		}
		unsigned slot_i = g_sms_seen_idx++ & 31u;
		g_sms_seen[slot_i].used = true;
		snprintf(g_sms_seen[slot_i].sender, sizeof(g_sms_seen[slot_i].sender), "%s", sender);
		memcpy(g_sms_seen[slot_i].scts, scts, 7);
		g_sms_seen[slot_i].ref = concat_ref;
		g_sms_seen[slot_i].seq = concat_seq;
	}
	int64_t now_ts = (int64_t)time(NULL);
	if (concat_total > 1 && concat_total <= 8 && concat_seq >= 1 && concat_seq <= concat_total) {
		struct wms_concat_slot *slot = NULL;
		for (int i = 0; i < 8; i++) {
			if (g_wms_concat[i].used && g_wms_concat[i].ref == concat_ref &&
			    g_wms_concat[i].total == concat_total &&
			    strcmp(g_wms_concat[i].sender, sender) == 0) {
				slot = &g_wms_concat[i];
				break;
			}
		}
		if (!slot) {
			for (int i = 0; i < 8; i++) {
				if (!g_wms_concat[i].used || now_ts - g_wms_concat[i].ts > 30) {
					slot = &g_wms_concat[i];
					memset(slot, 0, sizeof(*slot));
					slot->used = true;
					slot->ref = concat_ref;
					slot->total = concat_total;
					snprintf(slot->sender, sizeof(slot->sender), "%s", sender);
					slot->ts = now_ts;
					break;
				}
			}
		}
		if (slot) {
			snprintf(slot->parts[concat_seq - 1], sizeof(slot->parts[0]), "%s", text);
			slot->got_mask |= (uint8_t)(1u << (concat_seq - 1));
			slot->ts = now_ts;
			uint8_t full_mask = (uint8_t)((1u << concat_total) - 1u);
			if (slot->got_mask != full_mask)
				return; /* wait for remaining segments */
			char combined[4096];
			size_t co = 0;
			for (int p = 0; p < concat_total; p++) {
				size_t pl = strlen(slot->parts[p]);
				if (co + pl >= sizeof(combined)) pl = sizeof(combined) - 1 - co;
				memcpy(combined + co, slot->parts[p], pl);
				co += pl;
			}
			combined[co] = '\0';
			slot->used = false;
			if (ctx->on_sms_received)
				ctx->on_sms_received(ctx, sender, combined, now_ts, ctx->sms_user);
			return;
		}
	}

	if (ctx->on_sms_received)
		ctx->on_sms_received(ctx, sender, text, now_ts, ctx->sms_user);
}

static int qmi_send_fire_and_forget(struct qmi_ctx *ctx, uint32_t service, uint16_t msg_id,
				    const uint8_t *req_tlvs, size_t req_len)
{
	if (ctx->fd < 0 || req_len > 256)
		return -1;
	const struct qmi_srv_record *srv = find_service_rec(ctx, service);
	if (!srv)
		return -ENOENT;
	uint16_t txn = ctx->next_txn++;
	if (!txn)
		txn = ctx->next_txn++;
	uint32_t qmi_len = (uint32_t)(7 + req_len);
	uint32_t padded = (qmi_len + 3u) & ~3u;
	uint8_t frame[16 + 7 + 256 + 4];
	memset(frame, 0, 16 + padded);
	frame[0] = 3u;
	frame[1] = 1u;
	wr_le32(frame + 4, qmi_len);
	wr_le16(frame + 8, 1u);
	wr_le16(frame + 10, 0x4020u);
	wr_le16(frame + 12, (uint16_t)srv->node);
	wr_le16(frame + 14, (uint16_t)srv->port);
	uint8_t *q = frame + 16;
	q[0] = QMI_FLG_REQ;
	wr_le16(q + 1, txn);
	wr_le16(q + 3, msg_id);
	wr_le16(q + 5, (uint16_t)req_len);
	if (req_len && req_tlvs)
		memcpy(q + 7, req_tlvs, req_len);
	ssize_t wr = write(ctx->fd, frame, 16 + padded);
	wipe_sensitive(frame, 16 + padded);
	return wr == (ssize_t)(16 + padded) ? 0 : -EIO;
}

int qmi_wms_drain_stored(struct qmi_ctx *ctx)
{
	if (!ctx || ctx->fd < 0 || !qmi_has_service(ctx, QMI_SVC_WMS))
		return 0;
	int total = 0;
	static const uint8_t storages[2] = { 0x01u, 0x00u }; /* NV, then UIM */
	for (int si = 0; si < 2; si++) {
		uint8_t stype = storages[si];
		uint8_t mode = 0x01u; /* GW */
		uint8_t req[32], rsp[1024];
		size_t req_len = 0, rsp_len = 0;
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &stype, 1);
		qmi_tlv_put(req, sizeof(req), &req_len, 0x11, &mode, 1);
		if (qmi_request(ctx, QMI_SVC_WMS, 0x0031u, req, req_len, rsp, sizeof(rsp), &rsp_len, 2000) != 0 ||
		    qmi_check_result(rsp, rsp_len, NULL) != 0)
			continue;
		uint16_t ll = 0;
		const uint8_t *lv = qmi_tlv_find(rsp, rsp_len, 0x01, &ll);
		if (!lv || ll < 4) continue;
		uint32_t cnt = rd_le32(lv);
		if (cnt > 64) cnt = 64;
		uint32_t indices[64];
		uint32_t nidx = 0;
		for (uint32_t i = 0; i < cnt && (size_t)(4u + (i + 1u) * 5u) <= ll; i++) {
			uint32_t idx = rd_le32(lv + 4u + i * 5u);
			uint8_t tag = lv[4u + i * 5u + 4u];
			/* tag: 0=MT_READ, 1=MT_NOT_READ, 2=MO_SENT, 3=MO_NOT_SENT */
			if (tag == 0x00u || tag == 0x01u)
				indices[nidx++] = idx;
		}
		for (uint32_t i = 0; i < nidx; i++) {
			uint8_t rident[5];
			rident[0] = stype;
			wr_le32(rident + 1, indices[i]);
			req_len = 0;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x01, rident, 5);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &mode, 1);
			if (qmi_request(ctx, QMI_SVC_WMS, 0x0022u, req, req_len, rsp, sizeof(rsp), &rsp_len, 2000) == 0 &&
			    qmi_check_result(rsp, rsp_len, NULL) == 0) {
				uint16_t dl = 0;
				const uint8_t *dv = qmi_tlv_find(rsp, rsp_len, 0x01, &dl);
				if (dv && dl >= 4) {
					uint8_t fmt = dv[1];
					uint16_t plen = rd_le16(dv + 2);
					if (fmt == 0x06u && (size_t)(4u + plen) <= dl) {
						uint8_t pcopy[512];
						size_t clen = plen < sizeof(pcopy) ? plen : sizeof(pcopy);
						memcpy(pcopy, dv + 4, clen);
						wms_handle_deliver_pdu(ctx, pcopy, clen);
						total++;
					}
				}
			}
			/* Delete from NV/UIM so modem storage never fills up */
			req_len = 0;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &stype, 1);
			uint8_t idx_le[4]; wr_le32(idx_le, indices[i]);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x10, idx_le, 4);
			qmi_tlv_put(req, sizeof(req), &req_len, 0x12, &mode, 1);
			(void)qmi_request(ctx, QMI_SVC_WMS, 0x0024u, req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);
		}
	}
	return total;
}

static void wms_handle_event_ind(struct qmi_ctx *ctx, const uint8_t *tlvs, size_t tlv_len)
{
	/* Handle TLV 0x10 (stored MT message in NV/UIM) or TLV 0x13 (memory full) */
	uint16_t stl = 0;
	if (qmi_tlv_find(tlvs, tlv_len, 0x10, &stl) != NULL ||
	    qmi_tlv_find(tlvs, tlv_len, 0x13, &stl) != NULL) {
		ctx->wms_pending_drain = true;
	}
	uint16_t ml = 0;
	const uint8_t *mv = qmi_tlv_find(tlvs, tlv_len, 0x11, &ml);
	if (!mv || ml < 8) return;
	uint8_t ack_ind = mv[0];
	uint32_t txn_id = rd_le32(mv + 1);
	uint8_t fmt = mv[5];
	uint16_t dlen = rd_le16(mv + 6);
	/* Copy PDU before sending ACK; NEVER call qmi_request() synchronously inside
	 * pump_once() or ctx->rx_len will underflow and crash in memmove()! */
	uint8_t pdu_copy[512];
	size_t pdu_len = 0;
	if (fmt == 0x06u && (size_t)(8u + dlen) <= ml) {
		pdu_len = dlen < sizeof(pdu_copy) ? dlen : sizeof(pdu_copy);
		memcpy(pdu_copy, mv + 8, pdu_len);
	}
	if (ack_ind == 0) {
		uint8_t ack[6], req[24];
		size_t req_len = 0;
		wr_le32(ack, txn_id);
		ack[4] = 0x01u; /* WCDMA/GSM (GW); 0x00 is CDMA */
		ack[5] = 0x01u; /* success */
		qmi_tlv_put(req, sizeof(req), &req_len, 0x01, ack, 6);
		uint16_t ims_l = 0;
		const uint8_t *ims_v = qmi_tlv_find(tlvs, tlv_len, 0x18, &ims_l);
		if (ims_v && ims_l >= 1 && ims_v[0]) {
			uint8_t one = 1;
			qmi_tlv_put(req, sizeof(req), &req_len, 0x10, &one, 1); /* sms_on_ims */
		}
		(void)qmi_send_fire_and_forget(ctx, QMI_SVC_WMS, 0x0041u, req, req_len);
	}
	if (pdu_len > 0)
		wms_handle_deliver_pdu(ctx, pdu_copy, pdu_len);
}

int qmi_wms_query_smsc(struct qmi_cellular *qc, char *out_buf, size_t out_cap)
{
	if (!qc || !out_buf || out_cap == 0 || !qmi_has_service(qc, QMI_SVC_WMS))
		return -ENOENT;
	uint8_t rsp[128];
	size_t rsp_len = 0;
	if (qmi_request(qc, QMI_SVC_WMS, 0x0034u, NULL, 0, rsp, sizeof(rsp), &rsp_len, 2000) != 0)
		return -EIO;
	if (qmi_check_result(rsp, rsp_len, NULL) != 0)
		return -EIO;
	uint16_t al = 0;
	const uint8_t *av = qmi_tlv_find(rsp, rsp_len, 0x01, &al);
	if (!av || al < 4) return -ENOENT;
	uint8_t dlen = av[3];
	if (4u + dlen > al) dlen = (uint8_t)(al - 4u);
	if (dlen >= out_cap) dlen = (uint8_t)(out_cap - 1);
	memcpy(out_buf, av + 4, dlen);
	out_buf[dlen] = '\0';
	return 0;
}

static int wms_send_single_pdu(struct qmi_cellular *qc, const uint8_t *pdu, size_t plen)
{
	uint8_t raw[200], req[220], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	if (plen + 3 > sizeof(raw)) return -EMSGSIZE;
	raw[0] = 0x06u; /* FORMAT_GW_PP */
	wr_le16(raw + 1, (uint16_t)plen);
	memcpy(raw + 3, pdu, plen);
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, raw, (uint16_t)(3 + plen));
	int rc = qmi_request(qc, QMI_SVC_WMS, 0x0020u, req, req_len, rsp, sizeof(rsp), &rsp_len, 15000);
	if (rc < 0) return rc;
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0)
		return -(int)(qerr ? qerr : 1);
	return 0;
}

int qmi_wms_send_sms(struct qmi_cellular *qc, const char *dest, const char *text_utf8)
{
	if (!qc || !dest || !text_utf8 || !qmi_has_service(qc, QMI_SVC_WMS))
		return -ENOENT;

	char clean[40];
	size_t clen = 0;
	bool is_intl = false;
	for (size_t i = 0; dest[i] && clen + 1 < sizeof(clean); i++) {
		char c = dest[i];
		if (c == '+' && clen == 0) { is_intl = true; continue; }
		if (c >= '0' && c <= '9') clean[clen++] = c;
	}
	clean[clen] = '\0';
	if (clen == 0) return -EINVAL;

	/* Check if pure ASCII (printable 0x20..0x7e + \n \r) */
	bool pure_ascii = true;
	size_t tlen = strlen(text_utf8);
	for (size_t i = 0; i < tlen; i++) {
		uint8_t b = (uint8_t)text_utf8[i];
		if ((b < 0x20u && b != '\n' && b != '\r') || b > 0x7eu || b == '@' || b == '$' || b == '_') {
			pure_ascii = false;
			break;
		}
	}

	static uint8_t s_concat_ref = 1;
	uint8_t ref = s_concat_ref++;

	if (pure_ascii && tlen <= 160) {
		uint8_t pdu[180];
		size_t o = 0;
		pdu[o++] = 0x00u; /* SMSC len */
		pdu[o++] = 0x11u; /* SMS-SUBMIT + relative VP */
		pdu[o++] = 0x00u; /* TP-MR */
		pdu[o++] = (uint8_t)clen;
		pdu[o++] = is_intl ? 0x91u : 0x81u;
		for (size_t i = 0; i < clen; i += 2) {
			uint8_t lo = (uint8_t)(clean[i] - '0');
			uint8_t hi = (i + 1 < clen) ? (uint8_t)(clean[i + 1] - '0') : 0x0fu;
			pdu[o++] = (uint8_t)((hi << 4) | lo);
		}
		pdu[o++] = 0x00u; /* TP-PID */
		pdu[o++] = 0x00u; /* TP-DCS GSM-7 */
		pdu[o++] = 0xaau; /* TP-VP */
		pdu[o++] = (uint8_t)tlen;
		uint32_t acc = 0; int bits = 0;
		for (size_t i = 0; i < tlen; i++) {
			acc |= ((uint32_t)(text_utf8[i] & 0x7fu)) << bits;
			bits += 7;
			while (bits >= 8) { pdu[o++] = (uint8_t)(acc & 0xffu); acc >>= 8; bits -= 8; }
		}
		if (bits > 0) pdu[o++] = (uint8_t)(acc & 0xffu);
		return wms_send_single_pdu(qc, pdu, o);
	}

	/* Convert UTF-8 -> UTF-16BE (UCS-2) */
	uint16_t u16[1024];
	size_t ulen = 0;
	for (size_t i = 0; i < tlen && ulen < 1022; ) {
		uint8_t b = (uint8_t)text_utf8[i];
		uint32_t cp = 0;
		if (b < 0x80u) { cp = b; i += 1; }
		else if ((b & 0xe0u) == 0xc0u && i + 1 < tlen) {
			cp = ((uint32_t)(b & 0x1fu) << 6) | ((uint8_t)text_utf8[i + 1] & 0x3fu); i += 2;
		} else if ((b & 0xf0u) == 0xe0u && i + 2 < tlen) {
			cp = ((uint32_t)(b & 0x0fu) << 12) | (((uint8_t)text_utf8[i + 1] & 0x3fu) << 6) |
			     ((uint8_t)text_utf8[i + 2] & 0x3fu); i += 3;
		} else if ((b & 0xf8u) == 0xf0u && i + 3 < tlen) {
			cp = ((uint32_t)(b & 0x07u) << 18) | (((uint8_t)text_utf8[i + 1] & 0x3fu) << 12) |
			     (((uint8_t)text_utf8[i + 2] & 0x3fu) << 6) | ((uint8_t)text_utf8[i + 3] & 0x3fu); i += 4;
		} else { i += 1; continue; }
		if (cp < 0x10000u) {
			u16[ulen++] = (uint16_t)cp;
		} else {
			cp -= 0x10000u;
			u16[ulen++] = (uint16_t)(0xd800u + (cp >> 10));
			u16[ulen++] = (uint16_t)(0xdc00u + (cp & 0x3ffu));
		}
	}

	size_t max_seg = (ulen <= 70) ? 70 : 67;
	size_t nsegs = (ulen == 0) ? 1 : ((ulen + max_seg - 1) / max_seg);
	if (nsegs > 8) nsegs = 8;

	for (size_t s = 0; s < nsegs; s++) {
		size_t start = s * max_seg;
		size_t cnt = (start < ulen) ? (ulen - start) : 0;
		if (cnt > max_seg) cnt = max_seg;

		uint8_t pdu[180];
		size_t o = 0;
		pdu[o++] = 0x00u;
		pdu[o++] = (nsegs > 1) ? 0x51u : 0x11u; /* UDHI if multipart */
		pdu[o++] = 0x00u;
		pdu[o++] = (uint8_t)clen;
		pdu[o++] = is_intl ? 0x91u : 0x81u;
		for (size_t i = 0; i < clen; i += 2) {
			uint8_t lo = (uint8_t)(clean[i] - '0');
			uint8_t hi = (i + 1 < clen) ? (uint8_t)(clean[i + 1] - '0') : 0x0fu;
			pdu[o++] = (uint8_t)((hi << 4) | lo);
		}
		pdu[o++] = 0x00u; /* TP-PID */
		pdu[o++] = 0x08u; /* TP-DCS UCS-2 */
		pdu[o++] = 0xaau; /* TP-VP */
		uint8_t udl = (uint8_t)((nsegs > 1 ? 6 : 0) + cnt * 2);
		pdu[o++] = udl;
		if (nsegs > 1) {
			pdu[o++] = 0x05u; /* UDHL */
			pdu[o++] = 0x00u; /* IEI concat 8-bit */
			pdu[o++] = 0x03u; /* IEL */
			pdu[o++] = ref;
			pdu[o++] = (uint8_t)nsegs;
			pdu[o++] = (uint8_t)(s + 1);
		}
		for (size_t i = 0; i < cnt; i++) {
			pdu[o++] = (uint8_t)(u16[start + i] >> 8);
			pdu[o++] = (uint8_t)(u16[start + i] & 0xffu);
		}
		int rc = wms_send_single_pdu(qc, pdu, o);
		if (rc != 0) return rc;
	}
	return 0;
}

/* ---- Stage 7B WDS / WDA packet data session test & bring-up ---- */

static void fmt_ipv4_le(char *dst, size_t cap, uint32_t le_ip)
{
	struct in_addr a;
	a.s_addr = htonl(le_ip);
	if (!inet_ntop(AF_INET, &a, dst, (socklen_t)cap))
		dst[0] = '\0';
}

static void fmt_ipv6_be(char *dst, size_t cap, const uint8_t ip6[16])
{
	if (!inet_ntop(AF_INET6, ip6, dst, (socklen_t)cap))
		dst[0] = '\0';
}

static int wds_try_start_family(struct qmi_ctx *ctx, struct cellular_state *st,
				const char *apn, uint8_t ip_family)
{
	uint8_t req[256], rsp[1024];
	size_t req_len = 0, rsp_len = 0;

	/* Set client IP family preference (0x004d) */
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, &ip_family, 1);
	(void)qmi_request(ctx, QMI_SVC_WDS, QMI_WDS_SET_IP_FAMILY_PREF,
			  req, req_len, rsp, sizeof(rsp), &rsp_len, 1500);

	/* Start Network Interface (0x0020) */
	req_len = 0;
	if (apn && apn[0])
		qmi_tlv_put(req, sizeof(req), &req_len, 0x14, apn, (uint16_t)strlen(apn));
	qmi_tlv_put(req, sizeof(req), &req_len, 0x19, &ip_family, 1);

	int rc = qmi_request(ctx, QMI_SVC_WDS, QMI_WDS_START_NET_IFACE,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 10000);
	if (rc < 0)
		return rc;

	uint16_t el = 0;
	const uint8_t *ev = qmi_tlv_find(rsp, rsp_len, 0x10, &el);
	if (ev && el >= 4) {
		st->wds_end_reason_type = rd_le16(ev);
		st->wds_end_reason = rd_le16(ev + 2);
	}
	uint16_t qerr = 0;
	if (qmi_check_result(rsp, rsp_len, &qerr) != 0)
		return -(int)(qerr ? qerr : 1);

	uint16_t hl = 0;
	const uint8_t *hv = qmi_tlv_find(rsp, rsp_len, 0x01, &hl);
	if (!hv || hl < 4)
		return -1;
	st->wds_handle = rd_le32(hv);
	st->wds_ip_family = ip_family;
	st->data_connected = true;

	/* Query runtime settings (0x002d): APN, DNS, Gateway, IP, Mask, MTU */
	req_len = 0;
	uint8_t mask[4];
	wr_le32(mask, 0x0000ffffu);
	qmi_tlv_put(req, sizeof(req), &req_len, 0x10, mask, 4);
	if (qmi_request(ctx, QMI_SVC_WDS, QMI_WDS_GET_RUNTIME_SETTINGS,
			req, req_len, rsp, sizeof(rsp), &rsp_len, 2000) == 0 &&
	    qmi_check_result(rsp, rsp_len, NULL) == 0) {
		uint16_t l = 0;
		const uint8_t *v;
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x14, &l)) && l > 0)
			copy_clean_ascii(st->data_apn, sizeof(st->data_apn), v, l);
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x1e, &l)) && l >= 4)
			fmt_ipv4_le(st->data_ip, sizeof(st->data_ip), rd_le32(v));
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x20, &l)) && l >= 4)
			fmt_ipv4_le(st->data_gateway, sizeof(st->data_gateway), rd_le32(v));
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x21, &l)) && l >= 4)
			fmt_ipv4_le(st->data_netmask, sizeof(st->data_netmask), rd_le32(v));
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x15, &l)) && l >= 4)
			fmt_ipv4_le(st->data_dns1, sizeof(st->data_dns1), rd_le32(v));
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x16, &l)) && l >= 4)
			fmt_ipv4_le(st->data_dns2, sizeof(st->data_dns2), rd_le32(v));
		if (!st->data_ip[0] && (v = qmi_tlv_find(rsp, rsp_len, 0x25, &l)) && l >= 16)
			fmt_ipv6_be(st->data_ip, sizeof(st->data_ip), v);
		if (!st->data_gateway[0] && (v = qmi_tlv_find(rsp, rsp_len, 0x26, &l)) && l >= 16)
			fmt_ipv6_be(st->data_gateway, sizeof(st->data_gateway), v);
		if (!st->data_dns1[0] && (v = qmi_tlv_find(rsp, rsp_len, 0x27, &l)) && l >= 16)
			fmt_ipv6_be(st->data_dns1, sizeof(st->data_dns1), v);
		if (!st->data_dns2[0] && (v = qmi_tlv_find(rsp, rsp_len, 0x28, &l)) && l >= 16)
			fmt_ipv6_be(st->data_dns2, sizeof(st->data_dns2), v);
		if ((v = qmi_tlv_find(rsp, rsp_len, 0x29, &l)) && l >= 4)
			st->data_mtu = rd_le32(v);
	}
	return 0;
}

int qmi_wds_stop_session(struct qmi_ctx *ctx, struct cellular_state *st)
{
	if (!st->wds_handle || !qmi_has_service(ctx, QMI_SVC_WDS))
		return 0;
	uint8_t req[16], rsp[128];
	size_t req_len = 0, rsp_len = 0;
	uint8_t h[4];
	wr_le32(h, st->wds_handle);
	qmi_tlv_put(req, sizeof(req), &req_len, 0x01, h, 4);
	int rc = qmi_request(ctx, QMI_SVC_WDS, QMI_WDS_STOP_NET_IFACE,
			     req, req_len, rsp, sizeof(rsp), &rsp_len, 3000);
	st->wds_handle = 0;
	st->data_connected = false;
	return rc;
}

static bool contains_icase(const char *hay, const char *needle)
{
	if (!hay || !needle || !needle[0])
		return false;
	size_t nlen = strlen(needle);
	for (size_t i = 0; hay[i]; i++) {
		size_t j = 0;
		while (j < nlen && hay[i + j] &&
		       tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j]))
			j++;
		if (j == nlen)
			return true;
	}
	return false;
}

const char *qmi_resolve_fallback_apn(const struct cellular_state *st)
{
	const char *plmn_op = lookup_plmn_fallback(st->mcc, st->mnc);
	const char *cands[4] = { st->operator_name, st->spn_name, st->home_name, plmn_op };
	for (int i = 0; i < 4; i++) {
		const char *s = cands[i];
		if (!s || !s[0])
			continue;
		if (contains_icase(s, "cmcc") || contains_icase(s, "china mobile") || strstr(s, "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8"))
			return "cmnet";
		if (contains_icase(s, "unicom") || contains_icase(s, "cucc") || strstr(s, "\xe4\xb8\xad\xe5\x9b\xbd\xe8\x81\x94\xe9\x80\x9a"))
			return "3gnet";
		if (contains_icase(s, "telecom") || contains_icase(s, "ctcc") || strstr(s, "\xe4\xb8\xad\xe5\x9b\xbd\xe7\x94\xb5\xe4\xbf\xa1"))
			return "ctnet";
		if (contains_icase(s, "bsnl"))
			return "bsnlnet";
		if (contains_icase(s, "jio"))
			return "jionet";
		if (contains_icase(s, "airtel"))
			return "airtelgprs.com";
		if (contains_icase(s, "vodafone") || contains_icase(s, "idea") ||
		    !strcasecmp(s, "vi") || !strncasecmp(s, "vi ", 3))
			return "www";
	}
	return NULL;
}

int qmi_wds_test_session(struct qmi_ctx *ctx, struct cellular_state *st,
			 const char *apn, bool keep_up)
{
	uint8_t rsp[512];
	size_t rsp_len = 0;

	/* Configure SDX55M PCIe MHI IP_HW0 (ep=3 PCIE, iface=4) RAW_IP + QMAP v1 */
	if (qmi_has_service(ctx, QMI_SVC_WDA)) {
		uint8_t wreq[128]; size_t wl = 0;
		uint8_t qos = 0;
		uint8_t u4[4], ep[8];
		qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x10, &qos, 1);
		wr_le32(u4, 2u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x11, u4, 4); /* RAW_IP */
		wr_le32(u4, 5u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x12, u4, 4); /* UL QMAP */
		wr_le32(u4, 5u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x13, u4, 4); /* DL QMAP */
		wr_le32(u4, 8u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x15, u4, 4); /* DL max dgrams */
		wr_le32(u4, 4096u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x16, u4, 4); /* DL max size */
		wr_le32(ep, 3u); wr_le32(ep + 4, 4u); /* DATA_EP_TYPE_PCIE=3, iface=4 */
		qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x17, ep, 8);
		if (qmi_request(ctx, QMI_SVC_WDA, 0x0020u, wreq, wl, rsp, sizeof(rsp), &rsp_len, 2000) == 0 &&
		    qmi_check_result(rsp, rsp_len, NULL) == 0) {
			st->wda_probed = true;
			st->wda_link_prot = 2u;
			st->wda_dl_agg_prot = 5u;
		}
	}

	if (!qmi_has_service(ctx, QMI_SVC_WDS))
		return -ENOENT;

	/* Bind WDS client to PCIe ep=3, iface=4, mux_id=1 */
	{
		uint8_t breq[64]; size_t bl = 0;
		uint8_t ep[8], u4[4], mux = 1u;
		wr_le32(ep, 3u); wr_le32(ep + 4, 4u);
		qmi_tlv_put(breq, sizeof(breq), &bl, 0x10, ep, 8);
		qmi_tlv_put(breq, sizeof(breq), &bl, 0x11, &mux, 1);
		wr_le32(u4, 1u); qmi_tlv_put(breq, sizeof(breq), &bl, 0x13, u4, 4); /* TETHERED */
		(void)qmi_request(ctx, QMI_SVC_WDS, 0x00a2u, breq, bl, rsp, sizeof(rsp), &rsp_len, 2000);
	}

	/* Try IPv4 first; if carrier is IPv6-only (e.g. Jio 464XLAT), retry IPv6 */
	int rc = wds_try_start_family(ctx, st, apn, 4);
	if (rc != 0)
		rc = wds_try_start_family(ctx, st, apn, 6);

	/* If no explicit APN was configured and default attach profile failed, retry carrier APN */
	if (rc != 0 && (!apn || !apn[0])) {
		const char *fb_apn = qmi_resolve_fallback_apn(st);
		if (fb_apn && fb_apn[0]) {
			rc = wds_try_start_family(ctx, st, fb_apn, 4);
			if (rc != 0)
				rc = wds_try_start_family(ctx, st, fb_apn, 6);
			if (rc == 0 && !st->data_apn[0])
				snprintf(st->data_apn, sizeof(st->data_apn), "%s", fb_apn);
		}
	}

	if (rc == 0 && !keep_up) {
		/* Keep the discovered runtime settings in st for JSON output, but release call */
		uint32_t saved_fam = (uint32_t)st->wds_ip_family;
		(void)qmi_wds_stop_session(ctx, st);
		st->wds_ip_family = (int)saved_fam;
	}
	return rc;
}

/* ---- Redacted JSON output ---- */

static void json_escape(char *dst, size_t cap, const char *src)
{
	size_t o = 0;
	if (!cap)
		return;
	for (size_t i = 0; src && src[i] && o + 2 < cap; i++) {
		unsigned char c = (unsigned char)src[i];
		if (c == '"' || c == '\\') {
			if (o + 3 >= cap)
				break;
			dst[o++] = '\\';
			dst[o++] = (char)c;
		} else if (c >= 0x20 && c != 0x7f) {
			dst[o++] = (char)c;
		}
	}
	dst[o] = '\0';
}

int cellular_state_format_json(const struct cellular_state *st, char *buf, size_t cap)
{
	char op_esc[128], rev_esc[192], apn_esc[128], srv_buf[512];
	json_escape(op_esc, sizeof(op_esc), st->operator_name);
	json_escape(rev_esc, sizeof(rev_esc), st->modem_rev);
	json_escape(apn_esc, sizeof(apn_esc), st->data_apn);

	size_t so = 0;
	srv_buf[0] = '\0';
	for (uint32_t i = 0; i < st->servers_count; i++) {
		int w = snprintf(srv_buf + so, sizeof(srv_buf) - so,
				 "%s\"0x%02x\"", i ? ", " : "", st->servers_list[i]);
		if (w < 0 || (size_t)w >= sizeof(srv_buf) - so)
			break;
		so += (size_t)w;
	}

	char rssi_s[16] = "null", rsrp_s[16] = "null", rsrq_s[16] = "null";
	if (st->has_rssi)
		snprintf(rssi_s, sizeof(rssi_s), "%d", st->rssi_dbm);
	if (st->has_rsrp)
		snprintf(rsrp_s, sizeof(rsrp_s), "%d", st->rsrp_dbm);
	if (st->has_rsrq)
		snprintf(rsrq_s, sizeof(rsrq_s), "%d", st->rsrq_db);

	int n = snprintf(buf, cap,
		"{\n"
		"  \"qrtr_connected\": %s,\n"
		"  \"imei_present\": %s,\n"
		"  \"sim_present\": %s,\n"
		"  \"sim_slot\": %d,\n"
		"  \"sim_state\": \"%s\",\n"
		"  \"app_type\": \"%s\",\n"
		"  \"app_state\": \"%s\",\n"
		"  \"gw_provisioned\": %s,\n"
		"  \"radio_mode\": \"%s\",\n"
		"  \"dms_offline_reason\": %u,\n"
		"  \"dms_hw_restricted\": %s,\n"
		"  \"reg_state\": \"%s\",\n"
		"  \"last_reject_cause\": %u,\n"
		"  \"last_reject_domain\": %u,\n"
		"  \"roaming\": %s,\n"
		"  \"cs_attached\": %s,\n"
		"  \"ps_attached\": %s,\n"
		"  \"rat\": \"%s\",\n"
		"  \"mcc\": \"%s\",\n"
		"  \"mnc\": \"%s\",\n"
		"  \"operator_name\": \"%s\",\n"
		"  \"rssi_dbm\": %s,\n"
		"  \"rsrp_dbm\": %s,\n"
		"  \"rsrq_db\": %s,\n"
		"  \"bars_0_to_4\": %d,\n"
		"  \"voice_svc_ready\": %s,\n"
		"  \"lte_voice_support\": %s,\n"
		"  \"ims_voice_support\": %s,\n"
		"  \"active_calls\": %u,\n"
		"  \"last_call_state\": \"%s\",\n"
		"  \"last_call_end_reason\": %u,\n"
		"  \"wda_link_prot\": %u,\n"
		"  \"data_connected\": %s,\n"
		"  \"data_ip_family\": %d,\n"
		"  \"data_apn\": \"%s\",\n"
		"  \"data_ip\": \"%s\",\n"
		"  \"data_gateway\": \"%s\",\n"
		"  \"data_dns1\": \"%s\",\n"
		"  \"data_dns2\": \"%s\",\n"
		"  \"data_mtu\": %u,\n"
		"  \"wds_end_reason_type\": %u,\n"
		"  \"wds_end_reason\": %u,\n"
		"  \"modem_rev\": \"%s\",\n"
		"  \"servers_seen\": [%s],\n"
		"  \"updated_unix\": %lld\n"
		"}\n",
		st->qrtr_connected ? "true" : "false",
		st->imei_present ? "true" : "false",
		st->sim_present ? "true" : "false",
		st->sim_slot,
		st->sim_state,
		st->app_type,
		st->app_state,
		st->gw_provisioned ? "true" : "false",
		st->radio_mode,
		st->dms_offline_reason,
		st->dms_hw_restricted ? "true" : "false",
		st->reg_state,
		st->last_reject_cause,
		st->last_reject_domain,
		st->roaming ? "true" : "false",
		st->cs_attached ? "true" : "false",
		st->ps_attached ? "true" : "false",
		st->rat,
		st->mcc,
		st->mnc,
		op_esc,
		rssi_s,
		rsrp_s,
		rsrq_s,
		st->bars_0_to_4,
		st->voice_svc_ready ? "true" : "false",
		st->lte_voice_support ? "true" : "false",
		st->ims_voice_support ? "true" : "false",
		st->active_calls,
		st->last_call_state[0] ? st->last_call_state : "idle",
		st->last_call_end_reason,
		st->wda_link_prot,
		st->data_connected ? "true" : "false",
		st->wds_ip_family,
		apn_esc,
		st->data_ip,
		st->data_gateway,
		st->data_dns1,
		st->data_dns2,
		st->data_mtu,
		st->wds_end_reason_type,
		st->wds_end_reason,
		rev_esc,
		srv_buf,
		(long long)time(NULL));
	return (n > 0 && (size_t)n < cap) ? 0 : -1;
}

int cellular_state_write_json_file(const struct cellular_state *st, const char *path)
{
	char buf[4096];
	if (cellular_state_format_json(st, buf, sizeof(buf)) < 0)
		return -1;
	char tmp[256];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f)
		return -1;
	size_t l = strlen(buf);
	bool ok = (fwrite(buf, 1, l, f) == l);
	fclose(f);
	if (!ok || rename(tmp, path) < 0) {
		(void)unlink(tmp);
		return -1;
	}
	return 0;
}

/* ---- QMI_IMSDCM (service 770) server over /dev/cmi_qrtr2 (port 0x4030) for SDX55M VoLTE ---- */
static void imsdcm_qrtr_send(int fd, uint16_t dnode, uint16_t dport,
			     uint8_t flags, uint16_t txn, uint16_t msg_id,
			     const uint8_t *tlvs, size_t tlv_len)
{
	uint32_t qmi_len = (uint32_t)(7 + tlv_len);
	uint32_t padded = (qmi_len + 3u) & ~3u;
	uint8_t frame[16 + 7 + 512 + 4];
	if (tlv_len > 512) return;
	memset(frame, 0, 16 + padded);
	frame[0] = 3u;
	frame[1] = 1u;
	wr_le32(frame + 4, qmi_len);
	wr_le16(frame + 8, 1u);
	wr_le16(frame + 10, 0x4030u);
	wr_le16(frame + 12, dnode);
	wr_le16(frame + 14, dport);
	uint8_t *q = frame + 16;
	q[0] = flags;
	wr_le16(q + 1, txn);
	wr_le16(q + 3, msg_id);
	wr_le16(q + 5, (uint16_t)tlv_len);
	if (tlv_len && tlvs) memcpy(q + 7, tlvs, tlv_len);
	(void)write(fd, frame, 16 + padded);
}

static int imsdcm_wds_call(int fd, uint16_t wds_node, uint16_t wds_port,
			   uint16_t msg_id, const uint8_t *tlvs, size_t tlv_len,
			   uint8_t *rsp_tlvs, size_t rsp_cap, size_t *out_len)
{
	static uint16_t s_txn = 700;
	uint16_t txn = s_txn++;
	if (!txn) txn = s_txn++;
	imsdcm_qrtr_send(fd, wds_node, wds_port, 0x00, txn, msg_id, tlvs, tlv_len);
	uint64_t deadline = mono_ms() + 5000;
	uint8_t pkt[2048];
	while (mono_ms() < deadline) {
		struct pollfd pfd = { .fd = fd, .events = POLLIN };
		int pr = poll(&pfd, 1, 200);
		if (pr <= 0) continue;
		ssize_t r = read(fd, pkt, sizeof(pkt));
		if (r < 23 || pkt[0] != 3u || pkt[1] != 1u) continue;
		const uint8_t *q = pkt + 16;
		uint32_t ql = rd_le32(pkt + 4);
		if (ql < 7 || 16 + ql > (size_t)r) continue;
		if (q[0] == 0x02 && rd_le16(q + 1) == txn && rd_le16(q + 3) == msg_id) {
			uint16_t tl = rd_le16(q + 5);
			if (7u + tl > ql) tl = (uint16_t)(ql - 7u);
			size_t cp = tl < rsp_cap ? tl : rsp_cap;
			if (cp && rsp_tlvs) memcpy(rsp_tlvs, q + 7, cp);
			if (out_len) *out_len = cp;
			return 0;
		}
	}
	return -1;
}

static int imsdcm_bringup_pdn(int fd, uint16_t wds_n, uint16_t wds_p,
			      uint8_t profile_id, uint32_t req_family,
			      uint32_t *out_handle, uint32_t *out_family,
			      char *out_addr, size_t addr_cap)
{
	uint8_t req[64], rsp[512];
	size_t rlen = 0, off = 0;
	/* SDX55M PCIe MHI: EP_TYPE_PCIE=3, iface=4, mux_id=2 (IMS), client_type=1 */
	uint32_t ep[2] = { 3u, 4u };
	uint8_t mux = 2u;
	uint32_t ctype = 1u;
	qmi_tlv_put(req, sizeof(req), &off, 0x10, ep, 8);
	qmi_tlv_put(req, sizeof(req), &off, 0x11, &mux, 1);
	qmi_tlv_put(req, sizeof(req), &off, 0x13, &ctype, 4);
	(void)imsdcm_wds_call(fd, wds_n, wds_p, 0x00a2, req, off, rsp, sizeof(rsp), &rlen);

	uint8_t fam_try[2] = { (uint8_t)(req_family == 0 ? 0x04 : 0x06),
			       (uint8_t)(req_family == 0 ? 0x06 : 0x04) };
	for (int fi = 0; fi < 2; fi++) {
		uint8_t qfam = fam_try[fi];
		uint8_t pref[4] = { 0x01, 0x01, 0x00, qfam };
		(void)imsdcm_wds_call(fd, wds_n, wds_p, 0x004d, pref, 4, rsp, sizeof(rsp), &rlen);

		off = 0;
		qmi_tlv_put(req, sizeof(req), &off, 0x31, &profile_id, 1);
		qmi_tlv_put(req, sizeof(req), &off, 0x19, &qfam, 1);
		if (imsdcm_wds_call(fd, wds_n, wds_p, 0x0020, req, off, rsp, sizeof(rsp), &rlen) != 0)
			continue;
		if (qmi_check_result(rsp, rlen, NULL) != 0)
			continue;
		uint16_t rl = 0;
		const uint8_t *hv = qmi_tlv_find(rsp, rlen, 0x01, &rl);
		if (hv && rl >= 4) *out_handle = rd_le32(hv);

		uint8_t mask[4] = { 0xff, 0xff, 0x00, 0x00 };
		off = 0; qmi_tlv_put(req, sizeof(req), &off, 0x10, mask, 4);
		if (imsdcm_wds_call(fd, wds_n, wds_p, 0x002d, req, off, rsp, sizeof(rsp), &rlen) == 0) {
			if (qfam == 0x06) {
				const uint8_t *v6 = qmi_tlv_find(rsp, rlen, 0x25, &rl);
				if (v6 && rl >= 16) {
					inet_ntop(AF_INET6, v6, out_addr, (socklen_t)addr_cap);
					*out_family = 1;
					return 0;
				}
			} else {
				const uint8_t *v4 = qmi_tlv_find(rsp, rlen, 0x1e, &rl);
				if (v4 && rl >= 4) {
					struct in_addr ia;
					ia.s_addr = htonl(((uint32_t)v4[0]<<24)|((uint32_t)v4[1]<<16)|((uint32_t)v4[2]<<8)|v4[3]);
					inet_ntop(AF_INET, &ia, out_addr, (socklen_t)addr_cap);
					*out_family = 0;
					return 0;
				}
			}
		}
	}
	return -1;
}

void *cmi_imsdcm_thread(void *arg)
{
	(void)arg;
	sleep(12); /* let WDA + pdp_ip0 settle first */
	for (;;) {
		int fd = open("/dev/cmi_qrtr2", O_RDWR | O_NONBLOCK);
		if (fd < 0) { sleep(3); continue; }

		/* Discover WDS (0x01) and WDA (0x1a) from replayed NEW_SERVER packets */
		uint16_t wds_n = 0, wds_p = 0, wda_n = 0, wda_p = 0;
		uint8_t pkt[2048];
		uint64_t end = mono_ms() + 3000;
		while (mono_ms() < end) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			if (poll(&pfd, 1, 150) <= 0) {
				if (wds_p && wda_p) break;
				continue;
			}
			ssize_t r = read(fd, pkt, sizeof(pkt));
			if (r >= 36 && pkt[0] == 3u && pkt[1] == 4u) {
				uint32_t svc = rd_le32(pkt + 20);
				if (svc == 0x01u) {
					wds_n = (uint16_t)rd_le32(pkt + 28);
					wds_p = (uint16_t)rd_le32(pkt + 32);
				} else if (svc == 0x1au) {
					wda_n = (uint16_t)rd_le32(pkt + 28);
					wda_p = (uint16_t)rd_le32(pkt + 32);
				}
			}
		}
		if (!wds_p) { close(fd); sleep(3); continue; }

		/* Configure WDA RAW_IP + QMAP v1 on PCIe ep=3, iface=4 BEFORE any IMS or data PDN comes up! */
		if (wda_p) {
			uint8_t wreq[128], wrsp[256];
			size_t wl = 0, wrl = 0;
			uint8_t qos = 0, u4[4], ep[8];
			qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x10, &qos, 1);
			wr_le32(u4, 2u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x11, u4, 4); /* RAW_IP */
			wr_le32(u4, 5u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x12, u4, 4); /* UL QMAP */
			wr_le32(u4, 5u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x13, u4, 4); /* DL QMAP */
			wr_le32(u4, 8u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x15, u4, 4); /* DL max dgrams */
			wr_le32(u4, 4096u); qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x16, u4, 4); /* DL max size */
			wr_le32(ep, 3u); wr_le32(ep + 4, 4u); /* DATA_EP_TYPE_PCIE=3, iface=4 */
			qmi_tlv_put(wreq, sizeof(wreq), &wl, 0x17, ep, 8);
			int wrc = imsdcm_wds_call(fd, wda_n, wda_p, 0x0020, wreq, wl, wrsp, sizeof(wrsp), &wrl);
			uint16_t wqerr = 0;
			int wchk = (wrc == 0) ? qmi_check_result(wrsp, wrl, &wqerr) : -1;
			fprintf(stderr, "[imsdcm] pre-PDN WDA_SET_DATA_FORMAT (wda=%u:%u) rc=%d chk=%d qerr=%u\n",
			    wda_n, wda_p, wrc, wchk, wqerr);
			fflush(stderr);
		}

		/* Advertise QMI_IMSDCM (svc=770, inst=1) at local 1:0x4030 to SDX55M nodes 2 & 3 */
		for (uint16_t dn = 2u; dn <= 3u; dn++) {
			uint8_t pub[36];
			memset(pub, 0, sizeof(pub));
			pub[0] = 3u;        /* QRTR_PROTO_VER_2 */
			pub[1] = 4u;        /* QRTR_TYPE_NEW_SERVER */
			wr_le32(pub + 4, 20u);
			wr_le16(pub + 8, 1u);
			wr_le16(pub + 10, 0xfffeu);
			wr_le16(pub + 12, dn);
			wr_le16(pub + 14, 0xfffeu);
			wr_le32(pub + 16, 4u);       /* cmd = NEW_SERVER */
			wr_le32(pub + 20, 770u);     /* service = QMI_IMSDCM */
			wr_le32(pub + 24, 1u);       /* instance = 1 */
			wr_le32(pub + 28, 1u);       /* node = 1 (AP) */
			wr_le32(pub + 32, 0x4030u);  /* port = 0x4030 (/dev/cmi_qrtr2) */
			(void)write(fd, pub, sizeof(pub));
		}
		fprintf(stderr, "[imsdcm] published QMI_IMSDCM (770) on 1:0x4030 (wds=%u:%u)\n", wds_n, wds_p);
		fflush(stderr);

		uint32_t pdn_handle = 0;
		uint16_t ind_txn = 1;
		for (;;) {
			struct pollfd pfd = { .fd = fd, .events = POLLIN };
			int pr = poll(&pfd, 1, 2000);
			if (pr < 0) { if (errno == EINTR) continue; break; }
			if (pr == 0) continue;
			ssize_t r = read(fd, pkt, sizeof(pkt));
			if (r < 23 || pkt[0] != 3u || pkt[1] != 1u) continue;
			uint16_t snode = rd_le16(pkt + 8);
			uint16_t sport = rd_le16(pkt + 10);
			uint32_t ql = rd_le32(pkt + 4);
			if (ql < 7 || 16 + ql > (size_t)r) continue;
			const uint8_t *q = pkt + 16;
			if (q[0] != 0x00) continue; /* only QMI REQ */
			uint16_t txn = rd_le16(q + 1);
			uint16_t mid = rd_le16(q + 3);
			uint16_t tlen = rd_le16(q + 5);
			if (7u + tlen > ql) tlen = (uint16_t)(ql - 7u);
			const uint8_t *tlvs = q + 7;
			uint8_t ok_res[4] = { 0, 0, 0, 0 };

			if (mid == 0x0020) {
				uint16_t l = 0;
				uint32_t seq = 0, inst_id = 1, ip_fam = 1, prof = 2;
				const uint8_t *v;
				if ((v = qmi_tlv_find(tlvs, tlen, 0x10, &l)) && l >= 4) seq = rd_le32(v);
				if ((v = qmi_tlv_find(tlvs, tlen, 0x13, &l)) && l >= 4) inst_id = rd_le32(v);
				if ((v = qmi_tlv_find(tlvs, tlen, 0x01, &l)) && l >= 1) {
					uint8_t alen = v[0];
					if (1u + alen + 16u <= l) {
						const uint8_t *p = v + 1 + alen;
						ip_fam = rd_le32(p + 8);
						prof = rd_le16(p + 12);
					}
				}
				uint8_t out[192]; size_t off = 0; uint8_t pdp_id = 1;
				qmi_tlv_put(out, sizeof(out), &off, 0x02, ok_res, 4);
				qmi_tlv_put(out, sizeof(out), &off, 0x10, &pdp_id, 1);
				qmi_tlv_put(out, sizeof(out), &off, 0x11, &seq, 4);
				qmi_tlv_put(out, sizeof(out), &off, 0x12, &inst_id, 4);
				imsdcm_qrtr_send(fd, snode, sport, 0x02, txn, 0x0020, out, off);

				uint32_t got_fam = 1; char addr[128] = {0};
				if (imsdcm_bringup_pdn(fd, wds_n, wds_p, (uint8_t)(prof ? prof : 2), ip_fam,
						       &pdn_handle, &got_fam, addr, sizeof(addr)) == 0) {
					off = 0;
					qmi_tlv_put(out, sizeof(out), &off, 0x02, ok_res, 4);
					qmi_tlv_put(out, sizeof(out), &off, 0x01, &pdp_id, 1);
					qmi_tlv_put(out, sizeof(out), &off, 0x10, &seq, 4);
					uint8_t ainfo[140];
					memcpy(ainfo, &got_fam, 4);
					uint8_t al = (uint8_t)strlen(addr);
					ainfo[4] = al;
					memcpy(ainfo + 5, addr, al);
					qmi_tlv_put(out, sizeof(out), &off, 0x11, ainfo, (uint16_t)(5 + al));
					qmi_tlv_put(out, sizeof(out), &off, 0x12, &inst_id, 4);
					imsdcm_qrtr_send(fd, snode, sport, 0x04, ind_txn++, 0x0020, out, off);
					fprintf(stderr, "[imsdcm] VoLTE IMS PDN UP prof=%u fam=%u addr=%s\n", prof, got_fam, addr);
				} else {
					uint8_t fail_res[4] = { 0x01, 0x00, 0x0e, 0x00 };
					off = 0;
					qmi_tlv_put(out, sizeof(out), &off, 0x02, fail_res, 4);
					qmi_tlv_put(out, sizeof(out), &off, 0x01, &pdp_id, 1);
					qmi_tlv_put(out, sizeof(out), &off, 0x10, &seq, 4);
					qmi_tlv_put(out, sizeof(out), &off, 0x12, &inst_id, 4);
					imsdcm_qrtr_send(fd, snode, sport, 0x04, ind_txn++, 0x0020, out, off);
					fprintf(stderr, "[imsdcm] VoLTE IMS PDN FAILED prof=%u\n", prof);
				}
				fflush(stderr);
			} else if (mid == 0x0021) {
				uint16_t l = 0; uint8_t pdp_id = 1; uint32_t inst_id = 1;
				const uint8_t *v;
				if ((v = qmi_tlv_find(tlvs, tlen, 0x01, &l)) && l >= 1) pdp_id = v[0];
				if ((v = qmi_tlv_find(tlvs, tlen, 0x10, &l)) && l >= 4) inst_id = rd_le32(v);
				if (pdn_handle) {
					uint8_t sreq[16], srsp[128]; size_t soff = 0, srlen = 0;
					qmi_tlv_put(sreq, sizeof(sreq), &soff, 0x01, &pdn_handle, 4);
					(void)imsdcm_wds_call(fd, wds_n, wds_p, 0x0021, sreq, soff, srsp, sizeof(srsp), &srlen);
					pdn_handle = 0;
				}
				uint8_t out[64]; size_t off = 0;
				qmi_tlv_put(out, sizeof(out), &off, 0x02, ok_res, 4);
				qmi_tlv_put(out, sizeof(out), &off, 0x10, &pdp_id, 1);
				qmi_tlv_put(out, sizeof(out), &off, 0x11, &inst_id, 4);
				imsdcm_qrtr_send(fd, snode, sport, 0x02, txn, 0x0021, out, off);
				imsdcm_qrtr_send(fd, snode, sport, 0x04, ind_txn++, 0x0021, out, off);
			}
		}
		close(fd);
		sleep(2);
	}
	return NULL;
}
