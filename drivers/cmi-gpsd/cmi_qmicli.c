/*
 * cmi-qmicli: SDX55M 5G Modem QMI diagnostic & control CLI over /dev/cmi_qrtr2 (QRTR v2, port 0x4030)
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#define QRTR_DEV         "/dev/cmi_qrtr2"
#define QRTR_VER_2       3u
#define QRTR_TYPE_DATA   1u
#define QRTR_TYPE_NEW_SRV 4u
#define QRTR_TYPE_LOOKUP 10u
#define LOCAL_NODE       1u
#define LOCAL_PORT       0x4030u

struct srv_info {
    uint32_t svc, inst, node, port;
};
static struct srv_info g_srvs[128];
static int g_nsrvs = 0;
static uint16_t g_txn = 1;

static int qrtr_send(int fd, uint8_t type, uint16_t dnode, uint16_t dport, const void *pl, uint32_t plen)
{
    uint32_t padded = (plen + 3u) & ~3u;
    uint8_t buf[16 + 2048];
    if (padded > 2048u) return -1;
    memset(buf, 0, 16u + padded);
    buf[0] = QRTR_VER_2;
    buf[1] = type;
    memcpy(buf + 4, &plen, 4);
    uint16_t sn = LOCAL_NODE, sp = (type == QRTR_TYPE_DATA) ? LOCAL_PORT : 0xfffeu;
    memcpy(buf + 8,  &sn, 2);
    memcpy(buf + 10, &sp, 2);
    memcpy(buf + 12, &dnode, 2);
    memcpy(buf + 14, &dport, 2);
    if (plen && pl) memcpy(buf + 16, pl, plen);
    return (write(fd, buf, 16u + padded) == (ssize_t)(16u + padded)) ? 0 : -1;
}

static void record_srv(uint32_t svc, uint32_t inst, uint32_t node, uint32_t port)
{
    for (int i = 0; i < g_nsrvs; i++) {
        if (g_srvs[i].svc == svc && g_srvs[i].inst == inst && g_srvs[i].port == port)
            return;
    }
    if (g_nsrvs < 128) {
        g_srvs[g_nsrvs].svc = svc;
        g_srvs[g_nsrvs].inst = inst;
        g_srvs[g_nsrvs].node = node;
        g_srvs[g_nsrvs].port = port;
        g_nsrvs++;
    }
}

static void drain_servers(int fd)
{
    uint8_t buf[4096];
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    for (int i = 0; i < 128; i++) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 36) break;
        if (buf[0] == QRTR_VER_2 && buf[1] == QRTR_TYPE_NEW_SRV) {
            uint32_t svc, inst, node, port;
            memcpy(&svc,  buf + 20, 4);
            memcpy(&inst, buf + 24, 4);
            memcpy(&node, buf + 28, 4);
            memcpy(&port, buf + 32, 4);
            record_srv(svc, inst, node, port);
        }
    }
    /* Also issue lookup for core cellular services in case cache missed any */
    uint32_t want[] = { 0x01, 0x02, 0x03, 0x05, 0x09, 0x0b, 0x10, 0x1a, 0x24, 0x31, 0x42 };
    for (size_t k = 0; k < sizeof(want)/sizeof(want[0]); k++) {
        int have = 0;
        for (int i = 0; i < g_nsrvs; i++) if (g_srvs[i].svc == want[k]) { have = 1; break; }
        if (!have) {
            uint8_t ctrl[20] = {0};
            uint32_t cmd = QRTR_TYPE_LOOKUP;
            memcpy(ctrl + 0, &cmd, 4);
            memcpy(ctrl + 4, &want[k], 4);
            qrtr_send(fd, QRTR_TYPE_LOOKUP, 0xffffu, 0xfffeu, ctrl, sizeof(ctrl));
        }
    }
    usleep(150000);
    for (int i = 0; i < 64; i++) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 36) break;
        if (buf[0] == QRTR_VER_2 && buf[1] == QRTR_TYPE_NEW_SRV) {
            uint32_t svc, inst, node, port;
            memcpy(&svc,  buf + 20, 4);
            memcpy(&inst, buf + 24, 4);
            memcpy(&node, buf + 28, 4);
            memcpy(&port, buf + 32, 4);
            record_srv(svc, inst, node, port);
        }
    }
    fcntl(fd, F_SETFL, flags);
}

static int find_svc(uint32_t svc, uint16_t *node, uint16_t *port)
{
    for (int i = 0; i < g_nsrvs; i++) {
        if (g_srvs[i].svc == svc) {
            *node = (uint16_t)g_srvs[i].node;
            *port = (uint16_t)g_srvs[i].port;
            return 0;
        }
    }
    return -1;
}

static const uint8_t *find_tlv(const uint8_t *p, uint16_t len, uint8_t tag, uint16_t *out_len)
{
    uint16_t off = 0;
    while (off + 3 <= len) {
        uint8_t t = p[off];
        uint16_t l = (uint16_t)(p[off + 1] | (p[off + 2] << 8));
        if (off + 3 + l > len) break;
        if (t == tag) { *out_len = l; return p + off + 3; }
        off += 3 + l;
    }
    return NULL;
}

static int qmi_xact(int fd, uint32_t svc, uint16_t mid, const uint8_t *tlvs, uint16_t tlen,
                    uint8_t *out_pl, uint16_t *out_len, uint16_t *out_res, uint16_t *out_err)
{
    uint16_t node = 0, port = 0;
    if (find_svc(svc, &node, &port) != 0) {
        printf("  [svc 0x%x not found]\n", svc);
        return -1;
    }
    uint8_t pkt[7 + 512];
    uint16_t txn = g_txn++;
    pkt[0] = 0x00;
    pkt[1] = (uint8_t)(txn & 0xff);
    pkt[2] = (uint8_t)(txn >> 8);
    pkt[3] = (uint8_t)(mid & 0xff);
    pkt[4] = (uint8_t)(mid >> 8);
    pkt[5] = (uint8_t)(tlen & 0xff);
    pkt[6] = (uint8_t)(tlen >> 8);
    if (tlen && tlvs) memcpy(pkt + 7, tlvs, tlen);
    if (qrtr_send(fd, QRTR_TYPE_DATA, node, port, pkt, 7u + tlen) != 0) return -1;

    uint8_t rbuf[4096];
    for (int tries = 0; tries < 8; tries++) {
        ssize_t n = read(fd, rbuf, sizeof(rbuf));
        if (n < 23) continue;
        if (rbuf[0] != QRTR_VER_2 || rbuf[1] != QRTR_TYPE_DATA) continue;
        uint32_t qlen = 0;
        memcpy(&qlen, rbuf + 4, 4);
        if (qlen < 7 || 16u + qlen > (uint32_t)n) continue;
        const uint8_t *q = rbuf + 16;
        uint16_t rtxn = (uint16_t)(q[1] | (q[2] << 8));
        uint16_t rmid = (uint16_t)(q[3] | (q[4] << 8));
        uint16_t mlen = (uint16_t)(q[5] | (q[6] << 8));
        if (q[0] == 0x02 && rtxn == txn && rmid == mid && 7u + mlen <= qlen) {
            if (out_pl && mlen <= 2048) memcpy(out_pl, q + 7, mlen);
            if (out_len) *out_len = mlen;
            uint16_t rl = 0;
            const uint8_t *rt = find_tlv(q + 7, mlen, 0x02, &rl);
            if (rt && rl >= 4) {
                if (out_res) memcpy(out_res, rt, 2);
                if (out_err) memcpy(out_err, rt + 2, 2);
            }
            return 0;
        }
    }
    printf("  [svc 0x%x mid 0x%04x timeout]\n", svc, mid);
    return -2;
}

static void dump_tlvs(const uint8_t *pl, uint16_t len)
{
    uint16_t off = 0;
    while (off + 3 <= len) {
        uint8_t t = pl[off];
        uint16_t l = (uint16_t)(pl[off + 1] | (pl[off + 2] << 8));
        if (off + 3 + l > len) break;
        printf("    TLV 0x%02x (len=%u): ", t, l);
        for (uint16_t i = 0; i < l && i < 48; i++) printf("%02x", pl[off + 3 + i]);
        if (l > 48) printf("...");
        printf("\n");
        off += 3 + l;
    }
}

static const char *svc_name(uint32_t s)
{
    switch (s) {
    case 0x01: return "WDS";
    case 0x02: return "DMS";
    case 0x03: return "NAS";
    case 0x05: return "WMS";
    case 0x09: return "VOICE";
    case 0x0b: return "UIM";
    case 0x0f: return "TEST";
    case 0x10: return "LOC";
    case 0x1a: return "WDA";
    case 0x24: return "PDC";
    case 0x2a: return "IPA";
    case 0x31: return "DSD";
    case 0x42: return "SERVREG_LOC";
    default:   return "";
    }
}

static uint16_t diag_crc16(const uint8_t *buf, size_t len)
{
    uint16_t crc = 0xffff;
    for (size_t i = 0; i < len; i++) {
        uint8_t b = buf[i];
        for (int j = 0; j < 8; j++) {
            uint16_t bit = (crc ^ b) & 1u;
            crc >>= 1;
            if (bit) crc ^= 0x8408u;
            b >>= 1;
        }
    }
    return (uint16_t)(~crc);
}

static int diag_xact(int dfd, const uint8_t *cmd, size_t clen, uint8_t *out, size_t outsz)
{
    uint8_t hdlc[1024];
    size_t n = 0;
    uint16_t crc = diag_crc16(cmd, clen);
    uint8_t raw[512];
    if (clen + 2 > sizeof(raw)) return -1;
    memcpy(raw, cmd, clen);
    raw[clen] = (uint8_t)(crc & 0xff);
    raw[clen + 1] = (uint8_t)(crc >> 8);
    for (size_t i = 0; i < clen + 2; i++) {
        if (raw[i] == 0x7e || raw[i] == 0x7d) {
            hdlc[n++] = 0x7d;
            hdlc[n++] = raw[i] ^ 0x20u;
        } else {
            hdlc[n++] = raw[i];
        }
    }
    hdlc[n++] = 0x7e;
    if (write(dfd, hdlc, n) != (ssize_t)n) return -1;
    for (int t = 0; t < 6; t++) {
        ssize_t r = read(dfd, out, outsz);
        if (r > 0) return (int)r;
    }
    return -1;
}

static void run_diag_probe(void)
{
    int dfd = open("/dev/cmi_diag", O_RDWR);
    if (dfd < 0) { perror("open /dev/cmi_diag"); return; }
    uint8_t out[4096];
    /* 1. DIAG Version Info (0x00) */
    uint8_t c_ver[1] = { 0x00 };
    int r = diag_xact(dfd, c_ver, 1, out, sizeof(out));
    printf("DIAG VER (0x00): r=%d\n", r);
    if (r > 0) {
        printf("  ascii: ");
        for (int i = 0; i < r && i < 80; i++) putchar((out[i] >= 32 && out[i] < 127) ? out[i] : '.');
        printf("\n");
    }
    /* 2. DIAG Status (0x0C) */
    uint8_t c_st[1] = { 0x0c };
    r = diag_xact(dfd, c_st, 1, out, sizeof(out));
    printf("DIAG STATUS (0x0C): r=%d hex=", r);
    for (int i = 0; i < r && i < 32; i++) printf("%02x", out[i]);
    printf("\n");
    /* 3. DIAG NV_READ (0x26): NV 453 (FTM_MODE), NV 1878 (RF_HW_CONFIG), NV 10 (PREF_MODE), NV 550 (IMEI-len only) */
    uint16_t nvs[] = { 453, 1878, 10, 441, 946, 6828 };
    for (size_t k = 0; k < sizeof(nvs)/sizeof(nvs[0]); k++) {
        uint8_t c_nv[133];
        memset(c_nv, 0, sizeof(c_nv));
        c_nv[0] = 0x26;
        c_nv[1] = (uint8_t)(nvs[k] & 0xff);
        c_nv[2] = (uint8_t)(nvs[k] >> 8);
        r = diag_xact(dfd, c_nv, sizeof(c_nv), out, sizeof(out));
        printf("DIAG NV %u: r=%d hex=", nvs[k], r);
        for (int i = 0; i < r && i < 24; i++) printf("%02x", out[i]);
        printf("\n");
    }
    close(dfd);
}

int main(int argc, char **argv)
{
    if (argc > 1 && strcmp(argv[1], "diag") == 0) {
        run_diag_probe();
        return 0;
    }
    if (argc >= 3 && strcmp(argv[1], "diag-raw") == 0) {
        int dfd = open("/dev/cmi_diag", O_RDWR);
        if (dfd < 0) { perror("open /dev/cmi_diag"); return 1; }
        uint8_t cmd[512], out[4096];
        size_t clen = 0;
        const char *h = argv[2];
        for (size_t i = 0; h[i] && h[i+1] && clen < sizeof(cmd); i += 2) {
            unsigned v = 0; sscanf(h + i, "%2x", &v);
            cmd[clen++] = (uint8_t)v;
        }
        int r = diag_xact(dfd, cmd, clen, out, sizeof(out));
        printf("DIAG RAW r=%d\nHEX: ", r);
        for (int i = 0; i < r && i < 256; i++) printf("%02x", out[i]);
        printf("\nASC: ");
        for (int i = 0; i < r && i < 256; i++) putchar((out[i] >= 32 && out[i] < 127) ? out[i] : '.');
        printf("\n");
        close(dfd);
        return 0;
    }
    int fd = open(QRTR_DEV, O_RDWR);
    if (fd < 0) { perror("open /dev/cmi_qrtr2"); return 1; }
    drain_servers(fd);

    const char *cmd = (argc > 1) ? argv[1] : "status";
    if (strcmp(cmd, "list") == 0) {
        printf("QRTR services (%d):\n", g_nsrvs);
        for (int i = 0; i < g_nsrvs; i++) {
            printf("  svc=0x%04x %-12s inst=0x%04x node=%u port=%u\n",
                   g_srvs[i].svc, svc_name(g_srvs[i].svc),
                   g_srvs[i].inst, g_srvs[i].node, g_srvs[i].port);
        }
        close(fd);
        return 0;
    }

    uint8_t pl[2048];
    uint16_t mlen = 0, res = 0, err = 0;

    if (strcmp(cmd, "status") == 0) {
        printf("=== Services (%d) ===\n", g_nsrvs);
        for (int i = 0; i < g_nsrvs; i++) {
            if (svc_name(g_srvs[i].svc)[0])
                printf("  %-12s svc=0x%02x inst=0x%x @ %u:%u\n",
                       svc_name(g_srvs[i].svc), g_srvs[i].svc, g_srvs[i].inst,
                       g_srvs[i].node, g_srvs[i].port);
        }
        printf("=== DMS_GET_OPERATING_MODE (0x002D) ===\n");
        if (qmi_xact(fd, 0x02, 0x002D, NULL, 0, pl, &mlen, &res, &err) == 0) {
            printf("  res=%u err=%u\n", res, err);
            dump_tlvs(pl, mlen);
        }
        printf("=== DMS_GET_REV (0x0023) ===\n");
        if (qmi_xact(fd, 0x02, 0x0023, NULL, 0, pl, &mlen, &res, &err) == 0) {
            uint16_t l = 0;
            const uint8_t *t = find_tlv(pl, mlen, 0x01, &l);
            if (t) printf("  rev: %.*s\n", l, (const char *)t);
        }
        printf("=== UIM_GET_CARD_STATUS (0x002F) ===\n");
        if (qmi_xact(fd, 0x0B, 0x002F, NULL, 0, pl, &mlen, &res, &err) == 0) {
            printf("  res=%u err=%u\n", res, err);
            dump_tlvs(pl, mlen);
        }
        printf("=== NAS_GET_SERVING_SYSTEM (0x0024) ===\n");
        if (qmi_xact(fd, 0x03, 0x0024, NULL, 0, pl, &mlen, &res, &err) == 0) {
            printf("  res=%u err=%u\n", res, err);
            dump_tlvs(pl, mlen);
        }
        printf("=== NAS_GET_SYS_SEL_PREF (0x0034) ===\n");
        if (qmi_xact(fd, 0x03, 0x0034, NULL, 0, pl, &mlen, &res, &err) == 0) {
            printf("  res=%u err=%u\n", res, err);
            dump_tlvs(pl, mlen);
        }
        printf("=== PDC_GET_SELECTED_CONFIG (0x0020) ===\n");
        uint8_t pdc_tlv[4] = { 0x01, 1, 0, 1 }; /* config_type = 1 (SW) */
        if (qmi_xact(fd, 0x24, 0x0020, pdc_tlv, sizeof(pdc_tlv), pl, &mlen, &res, &err) == 0) {
            printf("  res=%u err=%u\n", res, err);
            dump_tlvs(pl, mlen);
        }
    } else if (strcmp(cmd, "online") == 0 || strcmp(cmd, "lpm") == 0 || strcmp(cmd, "reset") == 0) {
        uint8_t mode = (strcmp(cmd, "online") == 0) ? 0 : (strcmp(cmd, "lpm") == 0 ? 1 : 4);
        uint8_t tlv[4] = { 0x01, 1, 0, mode };
        if (qmi_xact(fd, 0x02, 0x002E, tlv, sizeof(tlv), pl, &mlen, &res, &err) == 0) {
            printf("DMS_SET_OP_MODE(%u) -> res=%u err=%u\n", mode, res, err);
            dump_tlvs(pl, mlen);
        }
    } else if (strcmp(cmd, "raw") == 0 && argc >= 4) {
        uint32_t svc = (uint32_t)strtoul(argv[2], NULL, 16);
        uint16_t mid = (uint16_t)strtoul(argv[3], NULL, 16);
        uint8_t tbuf[256];
        uint16_t tlen = 0;
        if (argc >= 5) {
            const char *h = argv[4];
            size_t hl = strlen(h);
            for (size_t i = 0; i + 1 < hl && tlen < sizeof(tbuf); i += 2) {
                unsigned v = 0;
                sscanf(h + i, "%2x", &v);
                tbuf[tlen++] = (uint8_t)v;
            }
        }
        if (qmi_xact(fd, svc, mid, tbuf, tlen, pl, &mlen, &res, &err) == 0) {
            printf("RAW svc=0x%x mid=0x%04x -> res=%u err=%u\n", svc, mid, res, err);
            dump_tlvs(pl, mlen);
        }
    }

    close(fd);
    return 0;
}
