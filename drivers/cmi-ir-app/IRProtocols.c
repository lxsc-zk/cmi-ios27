#include "IRProtocols.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define CMI_IR_DEV              "/dev/cmi_ir"
#define CMI_IR_IOC_SET_CARRIER  _IOW(0x49, 1, uint32_t)
#define CMI_IR_IOC_SET_DUTY     _IOW(0x49, 2, uint32_t)

int
ir_transmit(uint32_t freq_hz, uint32_t duty_pct, const uint32_t *pulses, size_t count, int *out_err)
{
    int fd = open(CMI_IR_DEV, O_WRONLY);
    if (fd < 0) {
        if (out_err) *out_err = errno;
        return -1;
    }
    ioctl(fd, CMI_IR_IOC_SET_CARRIER, &freq_hz);
    ioctl(fd, CMI_IR_IOC_SET_DUTY, &duty_pct);
    ssize_t nbytes = (ssize_t)(count * sizeof(uint32_t));
    ssize_t wr = write(fd, pulses, (size_t)nbytes);
    int saved = errno;
    close(fd);
    if (wr != nbytes) {
        if (out_err) *out_err = saved;
        return -1;
    }
    return 0;
}

/* ---- Generic pulse-distance emitter ---- */
static size_t
emit_bytes_lsb(const uint8_t *bs, size_t len, uint32_t hdr_m, uint32_t hdr_s,
               uint32_t bit_m, uint32_t one_s, uint32_t zero_s, uint32_t trail_s,
               uint32_t *out, size_t pos, size_t max_out)
{
    if (pos + 2 + len * 16 + 2 > max_out) return pos;
    if (hdr_m) { out[pos++] = hdr_m; out[pos++] = hdr_s; }
    for (size_t i = 0; i < len; i++) {
        for (int b = 0; b < 8; b++) {
            out[pos++] = bit_m;
            out[pos++] = (bs[i] & (1u << b)) ? one_s : zero_s;
        }
    }
    out[pos++] = bit_m;
    out[pos++] = trail_s;
    return pos;
}

static size_t
emit_bytes_msb(const uint8_t *bs, size_t len, uint32_t hdr_m, uint32_t hdr_s,
               uint32_t bit_m, uint32_t one_s, uint32_t zero_s, uint32_t trail_s,
               uint32_t *out, size_t pos, size_t max_out)
{
    if (pos + 2 + len * 16 + 2 > max_out) return pos;
    if (hdr_m) { out[pos++] = hdr_m; out[pos++] = hdr_s; }
    for (size_t i = 0; i < len; i++) {
        for (int b = 7; b >= 0; b--) {
            out[pos++] = bit_m;
            out[pos++] = (bs[i] & (1u << b)) ? one_s : zero_s;
        }
    }
    out[pos++] = bit_m;
    out[pos++] = trail_s;
    return pos;
}

/* ==================== AC ENCODERS ==================== */

static size_t
enc_tcl(const IRACState *st, int mode_variant, uint32_t *out, size_t max_out)
{
    /* mode_variant: 0=KuKong Dual-Frame (kk_3_28_8218), 1=TAC09CHSD single, 2=GZ055BE1 */
    const uint8_t mmap[5] = {0x08, 0x03, 0x02, 0x07, 0x01}; /* auto,cool,dry,fan,heat */
    const uint8_t fmap[4] = {0x00, 0x02, 0x03, 0x05};
    int temp = st->temp < 16 ? 16 : (st->temp > 31 ? 31 : st->temp);
    uint8_t mode = mmap[st->mode % 5];
    uint8_t tbyte = (mode == 0x03 || mode == 0x01) ? (uint8_t)(31 - temp) : 0x08;
    uint8_t fbyte = (mode == 0x02) ? 0x00 : fmap[st->fan & 3];
    uint8_t swing = st->swing ? 0x38 : 0x00;

    uint8_t f1[14] = {0x23,0xCB,0x26,0x02,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x25};
    uint8_t f2[14] = {0};
    f2[0] = 0x23; f2[1] = 0xCB; f2[2] = 0x26; f2[3] = 0x01; f2[4] = 0x00;
    f2[5] = (uint8_t)(((mode_variant == 1) ? 0x40 : 0x20) | (st->power ? 0x04 : 0x00));
    f2[6] = mode;
    f2[7] = tbyte;
    f2[8] = (uint8_t)(fbyte | swing | ((mode_variant == 2) ? 0x40 : 0x00));
    f2[12] = (mode_variant == 2) ? 0x00 : 0x80;
    uint8_t sum = 0;
    for (int i = 0; i < 13; i++) sum = (uint8_t)(sum + f2[i]);
    f2[13] = sum;

    size_t n = 0;
    if (mode_variant == 0) {
        n = emit_bytes_lsb(f1, 14, 3100, 1600, 480, 1100, 350, 70000, out, n, max_out);
        n = emit_bytes_lsb(f2, 14, 3100, 1600, 480, 1100, 350, 30000, out, n, max_out);
    } else {
        n = emit_bytes_lsb(f2, 14, 3000, 1650, 500, 1050, 325, 30000, out, n, max_out);
    }
    return n;
}

static size_t
enc_gree(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    /* variant: 0=YAW1F (standard), 1=YBOFB, 2=YAN1F1 */
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    uint8_t b[8] = {0};
    b[0] = (uint8_t)((st->mode % 5) | ((st->power ? 1u : 0u) << 3) | ((st->fan & 3u) << 4) | (st->swing ? 0x40 : 0x00));
    b[1] = (uint8_t)((temp - 16) & 0x0fu);
    b[2] = (variant == 1) ? 0x60 : 0x20;
    b[3] = 0x50;
    b[4] = st->swing ? 0x01 : 0x00;
    b[5] = (variant == 2) ? 0x00 : 0x20;
    b[6] = 0x00;
    uint8_t csum = (uint8_t)((((b[0] & 0xf) + (b[1] & 0xf) + (b[2] & 0xf) + (b[3] & 0xf) +
                               ((b[4] >> 4) & 0xf) + ((b[5] >> 4) & 0xf) + ((b[6] >> 4) & 0xf) + 10u) & 0xf));
    b[7] = (uint8_t)(csum << 4);

    size_t n = 0;
    if (max_out < 150) return 0;
    out[n++] = 9000; out[n++] = 4500;
    for (int i = 0; i < 4; i++)
        for (int bit = 0; bit < 8; bit++) { out[n++] = 620; out[n++] = (b[i] & (1u << bit)) ? 1660 : 540; }
    const int sep[3] = {0, 1, 0};
    for (int i = 0; i < 3; i++) { out[n++] = 620; out[n++] = sep[i] ? 1660 : 540; }
    out[n++] = 620; out[n++] = 19980;
    for (int i = 4; i < 8; i++)
        for (int bit = 0; bit < 8; bit++) { out[n++] = 620; out[n++] = (b[i] & (1u << bit)) ? 1660 : 540; }
    out[n++] = 620; out[n++] = 40000;
    return n;
}

static size_t
enc_midea(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    static const uint8_t tmap[14] = {0x0,0x1,0x3,0x2,0x6,0x7,0x5,0x4,0xc,0xd,0x9,0x8,0xa,0xb};
    uint8_t b0 = (variant == 1) ? 0xb9 : 0xb2;
    uint8_t b1 = 0xbf, b2 = 0x00;
    if (!st->power) {
        b1 = 0x7b; b2 = 0xe0;
    } else {
        const uint8_t fmap[4] = {0xb, 0x9, 0x5, 0x3};
        const uint8_t mmap[5] = {0x8, 0x0, 0x4, 0x4, 0xc};
        b1 = (uint8_t)((fmap[st->fan & 3] << 4) | 0x0fu);
        uint8_t mode = mmap[st->mode % 5];
        uint8_t tn = (st->mode == 3) ? 0xe : ((st->temp >= 17 && st->temp <= 30) ? tmap[st->temp - 17] : 0x0);
        b2 = (uint8_t)((tn << 4) | mode);
    }
    uint8_t bytes[6] = {b0, (uint8_t)~b0, b1, (uint8_t)~b1, b2, (uint8_t)~b2};
    size_t n = 0;
    n = emit_bytes_msb(bytes, 6, 4400, 4400, 540, 1620, 540, 5220, out, n, max_out);
    n = emit_bytes_msb(bytes, 6, 4400, 4400, 540, 1620, 540, 30000, out, n, max_out);
    return n;
}

static size_t
enc_haier(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    if (variant == 0) {
        /* Haier YR-W02 14 bytes MSB-first */
        const uint8_t mmap[5] = {0, 1, 2, 6, 4}; /* auto,cool,dry,fan,heat */
        const uint8_t fmap[4] = {5, 3, 2, 1};    /* auto,low,mid,high */
        uint8_t b[14] = {0};
        b[0] = 0xA6;
        b[1] = (uint8_t)(((temp - 16) << 4) | (st->swing ? 0x0c : 0x00));
        b[4] = (uint8_t)(st->power ? 0x40 : 0x00);
        b[5] = (uint8_t)(fmap[st->fan & 3] << 5);
        b[7] = (uint8_t)(mmap[st->mode % 5] << 5);
        b[12] = 0x05; /* Power/button */
        uint8_t sum = 0;
        for (int i = 0; i < 13; i++) sum = (uint8_t)(sum + b[i]);
        b[13] = sum;
        size_t n = 0;
        if (max_out < 240) return 0;
        out[n++] = 3000; out[n++] = 3000;
        n = emit_bytes_msb(b, 14, 3000, 4300, 520, 1650, 650, 30000, out, n, max_out);
        return n;
    } else {
        /* Haier HS057 9 bytes MSB-first */
        const uint8_t mmap[5] = {0, 1, 2, 4, 3};
        const uint8_t fmap[4] = {0, 3, 2, 1};
        uint8_t b[9] = {0};
        b[0] = 0xA5;
        b[1] = (uint8_t)((temp - 16) << 4);
        b[5] = (uint8_t)((fmap[st->fan & 3] << 5) | (st->power ? 0x00 : 0x00));
        b[6] = (uint8_t)((mmap[st->mode % 5] << 5) | (st->power ? 0x00 : 0x00));
        b[7] = st->power ? 0x20 : 0x00;
        uint8_t sum = 0;
        for (int i = 0; i < 8; i++) sum = (uint8_t)(sum + b[i]);
        b[8] = sum;
        size_t n = 0;
        out[n++] = 3000; out[n++] = 3000;
        return emit_bytes_msb(b, 9, 3000, 4300, 520, 1650, 650, 30000, out, n, max_out);
    }
}

static size_t
enc_aux(const IRACState *st, uint32_t *out, size_t max_out)
{
    /* AUX / YKR-H/102E 13-byte (104-bit) protocol, LSB-first */
    const uint8_t mmap[5] = {0x00, 0x01, 0x02, 0x06, 0x04}; /* auto,cool,dry,fan,heat */
    const uint8_t fmap[4] = {0x05, 0x03, 0x02, 0x01};
    int temp = st->temp < 16 ? 16 : (st->temp > 32 ? 32 : st->temp);
    uint8_t b[13] = {0};
    b[0] = 0xC3;
    b[1] = (uint8_t)(((temp - 8) << 3) | (st->swing ? 0x00 : 0x07));
    b[2] = 0x00;
    b[4] = (uint8_t)(fmap[st->fan & 3] << 5);
    b[6] = (uint8_t)(mmap[st->mode % 5] << 5);
    b[9] = (uint8_t)(st->power ? 0x20 : 0x00);
    uint8_t sum = 0;
    for (int i = 0; i < 12; i++) sum = (uint8_t)(sum + b[i]);
    b[12] = sum;
    return emit_bytes_lsb(b, 13, 9000, 4500, 560, 1690, 560, 30000, out, 0, max_out);
}

static size_t
enc_kelon(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    /* Hisense / Kelon 48-bit (6 bytes) or 168-bit */
    const uint8_t mmap[5] = {4, 1, 2, 3, 0}; /* auto,cool,dry,fan,heat */
    const uint8_t fmap[4] = {0, 1, 2, 3};
    int temp = st->temp < 18 ? 18 : (st->temp > 32 ? 32 : st->temp);
    if (variant == 0) {
        uint8_t b[6] = {0x83, 0x06, 0, 0, 0, 0};
        b[2] = (uint8_t)((st->power ? 0x04 : 0x00) | (fmap[st->fan & 3] & 3));
        b[3] = (uint8_t)(((temp - 18) << 4) | mmap[st->mode % 5]);
        b[4] = st->swing ? 0x01 : 0x00;
        b[5] = (uint8_t)((b[0] ^ b[1] ^ b[2] ^ b[3] ^ b[4]) & 0xff);
        return emit_bytes_lsb(b, 6, 9000, 4500, 560, 1680, 560, 30000, out, 0, max_out);
    } else {
        /* Kelon 168-bit (21 bytes = 6 + 8 + 7, Hisense mainstream) */
        uint8_t f1[6] = {0x83, 0x06, (uint8_t)(0x04 | fmap[st->fan & 3]), (uint8_t)(((temp - 18) << 4) | mmap[st->mode % 5]), 0x00, 0x00};
        f1[5] = (uint8_t)(f1[0] ^ f1[1] ^ f1[2] ^ f1[3] ^ f1[4]);
        size_t n = emit_bytes_lsb(f1, 6, 9000, 4500, 560, 1680, 560, 8000, out, 0, max_out);
        uint8_t f2[8] = {0x00, 0x00, 0x00, 0x00, (uint8_t)(st->power ? 0x04 : 0x00), 0x00, 0x00, 0x00};
        return emit_bytes_lsb(f2, 8, 0, 0, 560, 1680, 560, 30000, out, n, max_out);
    }
}

static size_t
enc_daikin(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    /* Daikin standard 3-frame (8+8+19 bytes) or 2-frame (7+13 bytes) */
    const uint8_t mmap[5] = {0x00, 0x30, 0x20, 0x60, 0x40};
    const uint8_t fmap[4] = {0xA0, 0x30, 0x50, 0x70};
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    uint8_t f1[8] = {0x11, 0xDA, 0x27, 0x00, 0xC5, 0x00, 0x00, 0xD7};
    uint8_t f2[8] = {0x11, 0xDA, 0x27, 0x00, 0x42, 0x00, 0x00, 0x54};
    uint8_t f3[19] = {0x11,0xDA,0x27,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xC1,0x80,0x00,0x00};
    f3[5] = (uint8_t)(mmap[st->mode % 5] | (st->power ? 0x09 : 0x08));
    f3[6] = (uint8_t)(temp * 2);
    f3[8] = (uint8_t)(fmap[st->fan & 3] | (st->swing ? 0x0F : 0x00));
    uint8_t sum = 0;
    for (int i = 0; i < 18; i++) sum = (uint8_t)(sum + f3[i]);
    f3[18] = sum;
    size_t n = 0;
    if (variant == 0) {
        n = emit_bytes_lsb(f1, 8, 3650, 1623, 428, 1280, 428, 29000, out, n, max_out);
        n = emit_bytes_lsb(f2, 8, 3650, 1623, 428, 1280, 428, 29000, out, n, max_out);
    }
    n = emit_bytes_lsb(f3, 19, 3650, 1623, 428, 1280, 428, 30000, out, n, max_out);
    return n;
}

static size_t
enc_mitsu(const IRACState *st, int variant, uint32_t *out, size_t max_out)
{
    int temp = st->temp < 16 ? 16 : (st->temp > 31 ? 31 : st->temp);
    if (variant == 0) {
        /* Mitsubishi Electric 144-bit (18 bytes) */
        const uint8_t mmap[5] = {0x20, 0x18, 0x10, 0x38, 0x08};
        const uint8_t fmap[4] = {0, 1, 3, 5};
        uint8_t b[18] = {0x23,0xCB,0x26,0x01,0x00,0x20,0x08,0x06,0x30,0x45,0x67,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
        b[5] = st->power ? 0x20 : 0x00;
        b[6] = mmap[st->mode % 5];
        b[7] = (uint8_t)(temp - 16);
        b[9] = (uint8_t)(fmap[st->fan & 3] | (st->swing ? 0x78 : 0x40));
        uint8_t sum = 0;
        for (int i = 0; i < 17; i++) sum = (uint8_t)(sum + b[i]);
        b[17] = sum;
        size_t n = emit_bytes_lsb(b, 18, 3400, 1750, 450, 1300, 420, 17100, out, 0, max_out);
        return emit_bytes_lsb(b, 18, 3400, 1750, 450, 1300, 420, 30000, out, n, max_out);
    } else {
        /* Mitsubishi Heavy 88-bit (11 bytes) */
        const uint8_t mmap[5] = {0, 2, 1, 3, 4};
        const uint8_t fmap[4] = {0, 2, 3, 4};
        uint8_t b[11] = {0x52, 0xAE, 0xC3, 0x26, 0xD9, 0x11, 0x00, 0x07, 0x00, 0x00, 0x00};
        b[9] = (uint8_t)((st->power ? 0x08 : 0x00) | mmap[st->mode % 5] | ((temp - 17) << 4));
        b[10] = (uint8_t)(~b[9]);
        b[7] = (uint8_t)((fmap[st->fan & 3] << 5) | 0x07);
        b[8] = (uint8_t)(~b[7]);
        return emit_bytes_lsb(b, 11, 3140, 1630, 400, 1200, 400, 30000, out, 0, max_out);
    }
}

static size_t
enc_panasonic_ac(const IRACState *st, uint32_t *out, size_t max_out)
{
    /* Panasonic AC 216-bit (8 + 19 bytes Kaseikyo) */
    const uint8_t mmap[5] = {0x00, 0x30, 0x20, 0x60, 0x40};
    const uint8_t fmap[4] = {0xA0, 0x30, 0x50, 0x70};
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    uint8_t f1[8] = {0x02, 0x20, 0xE0, 0x04, 0x00, 0x00, 0x00, 0x06};
    uint8_t f2[19] = {0x02,0x20,0xE0,0x04,0x00,0x00,0x00,0x80,0x00,0x00,0x00,0x0E,0xE0,0x00,0x00,0x89,0x00,0x00,0x00};
    f2[5] = (uint8_t)(mmap[st->mode % 5] | (st->power ? 0x09 : 0x08));
    f2[6] = (uint8_t)(temp * 2);
    f2[8] = (uint8_t)(fmap[st->fan & 3] | (st->swing ? 0x0F : 0x01));
    uint8_t sum = 0;
    for (int i = 0; i < 18; i++) sum = (uint8_t)(sum + f2[i]);
    f2[18] = sum;
    size_t n = emit_bytes_lsb(f1, 8, 3456, 1728, 432, 1296, 432, 10000, out, 0, max_out);
    return emit_bytes_lsb(f2, 19, 3456, 1728, 432, 1296, 432, 30000, out, n, max_out);
}

static size_t
enc_chigo(const IRACState *st, uint32_t *out, size_t max_out)
{
    /* Chigo / Changhong 96-bit (12 bytes) */
    const uint8_t mmap[5] = {0, 1, 2, 3, 4};
    int temp = st->temp < 16 ? 16 : (st->temp > 32 ? 32 : st->temp);
    uint8_t b[12] = {0};
    b[0] = (uint8_t)(0xFF); b[1] = 0x00;
    b[2] = (uint8_t)((st->power ? 0x01 : 0x00) | ((st->fan & 3) << 5));
    b[3] = (uint8_t)(~b[2]);
    b[4] = (uint8_t)(((32 - temp) << 3) | mmap[st->mode % 5]);
    b[5] = (uint8_t)(~b[4]);
    b[6] = st->swing ? 0x40 : 0x00;
    b[7] = (uint8_t)(~b[6]);
    b[8] = 0x00; b[9] = 0xFF;
    b[10] = 0x55; b[11] = 0xAA;
    return emit_bytes_msb(b, 12, 6200, 7400, 560, 1680, 560, 30000, out, 0, max_out);
}

static size_t
enc_samsung_ac(const IRACState *st, uint32_t *out, size_t max_out)
{
    const uint8_t mmap[5] = {0, 1, 2, 3, 4};
    const uint8_t fmap[4] = {0, 2, 4, 5};
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    uint8_t f1[7] = {0x02, 0x92, 0x0F, 0x00, 0x00, 0x00, 0xF0};
    uint8_t f2[7] = {0x01, 0xD2, 0x0F, 0x00, 0x00, 0x00, 0x00};
    f2[4] = (uint8_t)((temp - 16) << 4);
    f2[5] = (uint8_t)((fmap[st->fan & 3] << 1) | (mmap[st->mode % 5] << 4));
    f2[6] = st->power ? 0xF0 : 0xC0;
    size_t n = emit_bytes_lsb(f1, 7, 3000, 9000, 500, 1500, 500, 3000, out, 0, max_out);
    return emit_bytes_lsb(f2, 7, 3000, 9000, 500, 1500, 500, 30000, out, n, max_out);
}

static size_t
enc_lg_ac(const IRACState *st, uint32_t *out, size_t max_out)
{
    /* LG 28-bit AC protocol (MSB-first) */
    const uint8_t mmap[5] = {3, 0, 1, 2, 4};
    const uint8_t fmap[4] = {5, 0, 2, 4};
    int temp = st->temp < 18 ? 18 : (st->temp > 30 ? 30 : st->temp);
    uint32_t code = st->power
        ? ((0x8800000u) | ((uint32_t)mmap[st->mode % 5] << 12) | ((uint32_t)(temp - 15) << 8) | ((uint32_t)fmap[st->fan & 3] << 4))
        : 0x88C0051u;
    if (st->power) {
        uint32_t sum = ((code >> 16) & 0xf) + ((code >> 12) & 0xf) + ((code >> 8) & 0xf) + ((code >> 4) & 0xf);
        code |= (sum & 0xf);
    }
    size_t n = 0;
    if (max_out < 70) return 0;
    out[n++] = 3260; out[n++] = 9850;
    for (int b = 27; b >= 0; b--) {
        out[n++] = 550;
        out[n++] = (code & (1u << b)) ? 1580 : 550;
    }
    out[n++] = 550; out[n++] = 30000;
    return n;
}

static size_t
enc_sharp_ac(const IRACState *st, uint32_t *out, size_t max_out)
{
    const uint8_t mmap[5] = {0, 2, 3, 4, 1};
    const uint8_t fmap[4] = {2, 4, 3, 5};
    int temp = st->temp < 16 ? 16 : (st->temp > 30 ? 30 : st->temp);
    uint8_t b[13] = {0xAA, 0x5A, 0xCF, 0x10, 0x00, 0x11, 0x20, 0x00, 0x08, 0x80, 0x00, 0xE0, 0x00};
    b[4] = (uint8_t)((temp - 15) | 0xC0);
    b[5] = st->power ? 0x11 : 0x21;
    b[6] = (uint8_t)(mmap[st->mode % 5] | (fmap[st->fan & 3] << 4));
    uint8_t x = 0;
    for (int i = 0; i < 12; i++) x ^= b[i];
    b[12] = (uint8_t)(((x ^ (x >> 4)) & 0x0f) << 4 | 0x01);
    return emit_bytes_lsb(b, 13, 3800, 1900, 470, 1400, 430, 30000, out, 0, max_out);
}

static size_t
enc_toshiba_ac(const IRACState *st, uint32_t *out, size_t max_out)
{
    const uint8_t mmap[5] = {0, 1, 2, 4, 3};
    const uint8_t fmap[4] = {0, 2, 4, 6};
    int temp = st->temp < 17 ? 17 : (st->temp > 30 ? 30 : st->temp);
    uint8_t b[9] = {0xF2, 0x0D, 0x03, 0xFC, 0x01, 0x00, 0x00, 0x00, 0x00};
    b[5] = (uint8_t)((temp - 17) << 4);
    b[6] = st->power ? (uint8_t)(mmap[st->mode % 5] | (fmap[st->fan & 3] << 5)) : 0x07;
    uint8_t x = 0;
    for (int i = 0; i < 8; i++) x ^= b[i];
    b[8] = x;
    size_t n = emit_bytes_msb(b, 9, 4400, 4300, 540, 1600, 540, 7400, out, 0, max_out);
    return emit_bytes_msb(b, 9, 4400, 4300, 540, 1600, 540, 30000, out, n, max_out);
}

size_t
ir_encode_ac(const IRScheme *scheme, const IRACState *st, uint32_t *out, size_t max_out)
{
    switch (scheme->proto) {
    case IR_PROTO_TCL_DUAL:     return enc_tcl(st, 0, out, max_out);
    case IR_PROTO_TCL_TAC:      return enc_tcl(st, 1, out, max_out);
    case IR_PROTO_TCL_GZ:       return enc_tcl(st, 2, out, max_out);
    case IR_PROTO_GREE_YAW1F:   return enc_gree(st, 0, out, max_out);
    case IR_PROTO_GREE_YBOFB:   return enc_gree(st, 1, out, max_out);
    case IR_PROTO_GREE_YAN1F1:  return enc_gree(st, 2, out, max_out);
    case IR_PROTO_MIDEA_COOLIX: return enc_midea(st, 0, out, max_out);
    case IR_PROTO_MIDEA_R05D:   return enc_midea(st, 1, out, max_out);
    case IR_PROTO_HAIER_YRW02:  return enc_haier(st, 0, out, max_out);
    case IR_PROTO_HAIER_HS057:  return enc_haier(st, 1, out, max_out);
    case IR_PROTO_AUX_104:      return enc_aux(st, out, max_out);
    case IR_PROTO_KELON_48:     return enc_kelon(st, 0, out, max_out);
    case IR_PROTO_KELON_168:    return enc_kelon(st, 1, out, max_out);
    case IR_PROTO_DAIKIN_280:   return enc_daikin(st, 0, out, max_out);
    case IR_PROTO_DAIKIN_160:   return enc_daikin(st, 1, out, max_out);
    case IR_PROTO_MITSU_144:    return enc_mitsu(st, 0, out, max_out);
    case IR_PROTO_MITSU_HEAVY88:return enc_mitsu(st, 1, out, max_out);
    case IR_PROTO_PANASONIC_AC: return enc_panasonic_ac(st, out, max_out);
    case IR_PROTO_CHIGO_96:     return enc_chigo(st, out, max_out);
    case IR_PROTO_SAMSUNG_AC:   return enc_samsung_ac(st, out, max_out);
    case IR_PROTO_LG_AC:        return enc_lg_ac(st, out, max_out);
    case IR_PROTO_SHARP_AC:     return enc_sharp_ac(st, out, max_out);
    case IR_PROTO_TOSHIBA_AC:   return enc_toshiba_ac(st, out, max_out);
    default:                    return enc_tcl(st, 0, out, max_out);
    }
}

/* ==================== KEY-BASED ENCODERS (TV / BOX / FAN) ==================== */

size_t
ir_encode_nec_raw(uint8_t addr, uint8_t cmd, uint32_t *out)
{
    uint8_t b[4] = { addr, (uint8_t)~addr, cmd, (uint8_t)~cmd };
    return emit_bytes_lsb(b, 4, 9000, 4500, 560, 1690, 560, 40000, out, 0, 128);
}

size_t
ir_encode_key(const IRScheme *scheme, IRKeyCode key, uint32_t *out, size_t max_out)
{
    if (key >= IR_KEY_MAX) return 0;
    uint16_t cmd = scheme->keys[key];
    if (cmd == 0xFFFFu) return 0;

    switch (scheme->proto) {
    case IR_PROTO_NEC: {
        uint8_t a = (uint8_t)(scheme->addr & 0xff);
        uint8_t c = (uint8_t)(cmd & 0xff);
        uint8_t b[4] = { a, (uint8_t)~a, c, (uint8_t)~c };
        return emit_bytes_lsb(b, 4, 9000, 4500, 560, 1690, 560, 40000, out, 0, max_out);
    }
    case IR_PROTO_NEC_EXT: {
        uint8_t b[4] = {
            (uint8_t)(scheme->addr & 0xff),
            (uint8_t)((scheme->addr >> 8) & 0xff),
            (uint8_t)(cmd & 0xff),
            (uint8_t)(~(cmd & 0xff))
        };
        return emit_bytes_lsb(b, 4, 9000, 4500, 560, 1690, 560, 40000, out, 0, max_out);
    }
    case IR_PROTO_SAMSUNG32: {
        uint8_t a = (uint8_t)(scheme->addr & 0xff);
        uint8_t c = (uint8_t)(cmd & 0xff);
        uint8_t b[4] = { a, a, c, (uint8_t)~c };
        return emit_bytes_lsb(b, 4, 4500, 4500, 560, 1690, 560, 40000, out, 0, max_out);
    }
    case IR_PROTO_SONY12:
    case IR_PROTO_SONY15: {
        int bits = (scheme->proto == IR_PROTO_SONY12) ? 12 : 15;
        uint32_t f = (cmd & 0x7fu) | (scheme->addr << 7);
        size_t n = 0;
        for (int rep = 0; rep < 3; rep++) {
            if (n + (size_t)bits * 2 + 2 > max_out) break;
            out[n++] = 2400; out[n++] = 600;
            for (int i = 0; i < bits; i++) {
                out[n++] = (f & (1u << i)) ? 1200 : 600;
                out[n++] = 600;
            }
            out[n - 1] = 25000;
        }
        return n;
    }
    case IR_PROTO_PANASONIC_TV: {
        uint8_t b[6] = {
            0x02, 0x20,
            (uint8_t)(scheme->addr & 0xff),
            (uint8_t)((scheme->addr >> 8) & 0xff),
            (uint8_t)(cmd & 0xff), 0
        };
        b[5] = (uint8_t)(b[2] ^ b[3] ^ b[4]);
        return emit_bytes_lsb(b, 6, 3500, 1750, 435, 1300, 435, 40000, out, 0, max_out);
    }
    case IR_PROTO_RC5: {
        /* Philips RC5 (14-bit Manchester @ 36kHz, simplified pulse-pair encoding) */
        uint16_t f = (uint16_t)(0x3000u | ((scheme->addr & 0x1fu) << 6) | (cmd & 0x3fu));
        size_t n = 0;
        for (int i = 13; i >= 0 && n + 2 < max_out; i--) {
            out[n++] = 889;
            out[n++] = (f & (1u << i)) ? 889 : 1778;
        }
        out[n - 1] = 40000;
        return n;
    }
    case IR_PROTO_SHARP15: {
        uint16_t f = (uint16_t)((scheme->addr & 0x1fu) | ((cmd & 0xffu) << 5) | (1u << 13));
        size_t n = 0;
        for (int rep = 0; rep < 2; rep++) {
            uint16_t v = (rep == 0) ? f : (uint16_t)((f & 0x1fu) | ((~f) & 0x7fe0u));
            for (int i = 0; i < 15 && n + 2 < max_out; i++) {
                out[n++] = 320;
                out[n++] = (v & (1u << i)) ? 1680 : 680;
            }
            out[n++] = 320; out[n++] = 40000;
        }
        return n;
    }
    default:
        return 0;
    }
}

/* ==================== MULTI-BRAND SCHEME CATALOG ==================== */

#define AC_SCHEME(id, lbl, pr) { id, lbl, pr, 38000, 0, {0} }

static const IRScheme s_ac_tcl[] = {
    AC_SCHEME("tcl_dual", "TCL 主流双帧 (方案 1)", IR_PROTO_TCL_DUAL),
    AC_SCHEME("tcl_tac",  "TCL 单帧 TAC (方案 2)", IR_PROTO_TCL_TAC),
    AC_SCHEME("tcl_gz",   "TCL 经典 GZ (方案 3)",  IR_PROTO_TCL_GZ),
    AC_SCHEME("tcl_mid",  "TCL 兼容美的 (方案 4)", IR_PROTO_MIDEA_COOLIX),
    AC_SCHEME("tcl_gree", "TCL 兼容格力 (方案 5)", IR_PROTO_GREE_YAW1F),
};
static const IRScheme s_ac_gree[] = {
    AC_SCHEME("gree_1", "格力 YAW1F 主流 (方案 1)", IR_PROTO_GREE_YAW1F),
    AC_SCHEME("gree_2", "格力 YBOFB (方案 2)",      IR_PROTO_GREE_YBOFB),
    AC_SCHEME("gree_3", "格力 YAN1F1 (方案 3)",     IR_PROTO_GREE_YAN1F1),
    AC_SCHEME("gree_4", "格力 兼容美的 (方案 4)",   IR_PROTO_MIDEA_COOLIX),
};
static const IRScheme s_ac_midea[] = {
    AC_SCHEME("mid_1", "美的 Coolix 主流 (方案 1)", IR_PROTO_MIDEA_COOLIX),
    AC_SCHEME("mid_2", "美的 R05D (方案 2)",        IR_PROTO_MIDEA_R05D),
    AC_SCHEME("mid_3", "美的 兼容 TCL (方案 3)",    IR_PROTO_TCL_DUAL),
    AC_SCHEME("mid_4", "美的 兼容格力 (方案 4)",    IR_PROTO_GREE_YAW1F),
};
static const IRScheme s_ac_haier[] = {
    AC_SCHEME("haier_1", "海尔 YR-W02 主流 (方案 1)", IR_PROTO_HAIER_YRW02),
    AC_SCHEME("haier_2", "海尔 HS057 经典 (方案 2)",  IR_PROTO_HAIER_HS057),
    AC_SCHEME("haier_3", "海尔 兼容奥克斯 (方案 3)",  IR_PROTO_AUX_104),
};
static const IRScheme s_ac_aux[] = {
    AC_SCHEME("aux_1", "奥克斯 104-bit 主流 (方案 1)", IR_PROTO_AUX_104),
    AC_SCHEME("aux_2", "奥克斯 兼容格力 (方案 2)",     IR_PROTO_GREE_YAW1F),
    AC_SCHEME("aux_3", "奥克斯 兼容美的 (方案 3)",     IR_PROTO_MIDEA_COOLIX),
    AC_SCHEME("aux_4", "奥克斯 兼容 TCL (方案 4)",     IR_PROTO_TCL_DUAL),
};
static const IRScheme s_ac_xiaomi[] = {
    AC_SCHEME("mi_1", "小米/米家 方案 1 (美的系)", IR_PROTO_MIDEA_COOLIX),
    AC_SCHEME("mi_2", "小米/米家 方案 2 (TCL系)",  IR_PROTO_TCL_DUAL),
    AC_SCHEME("mi_3", "小米/米家 方案 3 (长虹系)", IR_PROTO_CHIGO_96),
    AC_SCHEME("mi_4", "小米/米家 方案 4 (格力系)", IR_PROTO_GREE_YAW1F),
};
static const IRScheme s_ac_hisense[] = {
    AC_SCHEME("his_1", "海信/科龙 48-bit (方案 1)",  IR_PROTO_KELON_48),
    AC_SCHEME("his_2", "海信/科龙 168-bit (方案 2)", IR_PROTO_KELON_168),
    AC_SCHEME("his_3", "海信 兼容 TCL (方案 3)",     IR_PROTO_TCL_DUAL),
};
static const IRScheme s_ac_daikin[] = {
    AC_SCHEME("dk_1", "大金 280-bit 主流 (方案 1)", IR_PROTO_DAIKIN_280),
    AC_SCHEME("dk_2", "大金 160-bit (方案 2)",      IR_PROTO_DAIKIN_160),
};
static const IRScheme s_ac_mitsu[] = {
    AC_SCHEME("mit_1", "三菱电机 144-bit (方案 1)", IR_PROTO_MITSU_144),
    AC_SCHEME("mit_2", "三菱重工 88-bit (方案 2)",  IR_PROTO_MITSU_HEAVY88),
};
static const IRScheme s_ac_panasonic[] = {
    AC_SCHEME("pan_1", "松下 216-bit 主流 (方案 1)", IR_PROTO_PANASONIC_AC),
    AC_SCHEME("pan_2", "松下 兼容美的 (方案 2)",     IR_PROTO_MIDEA_COOLIX),
};
static const IRScheme s_ac_chigo[] = {
    AC_SCHEME("chi_1", "志高/长虹 96-bit (方案 1)", IR_PROTO_CHIGO_96),
    AC_SCHEME("chi_2", "志高/长虹 兼容奥克斯 (方案 2)", IR_PROTO_AUX_104),
    AC_SCHEME("chi_3", "志高/长虹 兼容美的 (方案 3)",   IR_PROTO_MIDEA_COOLIX),
};
static const IRScheme s_ac_samsung[] = {
    AC_SCHEME("sam_1", "三星 112-bit (方案 1)", IR_PROTO_SAMSUNG_AC),
    AC_SCHEME("sam_2", "三星 兼容美的 (方案 2)", IR_PROTO_MIDEA_COOLIX),
};
static const IRScheme s_ac_lg[] = {
    AC_SCHEME("lg_1", "LG 28-bit 主流 (方案 1)", IR_PROTO_LG_AC),
    AC_SCHEME("lg_2", "LG 兼容美的 (方案 2)",    IR_PROTO_MIDEA_COOLIX),
};
static const IRScheme s_ac_sharp[] = {
    AC_SCHEME("shp_1", "夏普 104-bit (方案 1)", IR_PROTO_SHARP_AC),
    AC_SCHEME("shp_2", "夏普 兼容东芝 (方案 2)", IR_PROTO_TOSHIBA_AC),
};
static const IRScheme s_ac_toshiba[] = {
    AC_SCHEME("tos_1", "东芝 72-bit 主流 (方案 1)", IR_PROTO_TOSHIBA_AC),
    AC_SCHEME("tos_2", "东芝 兼容美的 (方案 2)",    IR_PROTO_MIDEA_COOLIX),
};

/* TV / Box / Fan keymaps:
   [PWR, MUTE, SRC, VOL+, VOL-, CH+, CH-, UP, DOWN, LEFT, RIGHT, OK, BACK, HOME, MENU, F_SPD, F_SWG, F_MOD, F_TMR] */
#define U 0xFFFF

static const IRScheme s_tv_xiaomi[] = {
    { "mi_tv1", "小米电视 NEC (方案 1)", IR_PROTO_NEC_EXT, 38000, 0x8604,
      { 0x08, 0x09, 0x1C, 0x15, 0x16, U, U, 0x11, 0x12, 0x13, 0x14, 0x10, 0x0E, 0x0D, 0x0F, U, U, U, U } },
    { "mi_tv2", "小米电视 通用 NEC (方案 2)", IR_PROTO_NEC, 38000, 0x04,
      { 0x08, 0x09, 0x0B, 0x02, 0x03, 0x00, 0x01, 0x40, 0x41, 0x07, 0x06, 0x44, 0x28, 0x7C, 0x43, U, U, U, U } },
};
static const IRScheme s_tv_hisense[] = {
    { "his_tv1", "海信电视 主流 (方案 1)", IR_PROTO_NEC, 38000, 0x00,
      { 0x0D, 0x0E, 0x12, 0x44, 0x43, 0x4A, 0x4B, 0x16, 0x17, 0x19, 0x18, 0x15, 0x48, 0x52, 0x14, U, U, U, U } },
    { "his_tv2", "海信电视 扩展 (方案 2)", IR_PROTO_NEC_EXT, 38000, 0xBF00,
      { 0x0D, 0x0E, 0x12, 0x44, 0x43, 0x4A, 0x4B, 0x16, 0x17, 0x19, 0x18, 0x15, 0x48, 0x52, 0x14, U, U, U, U } },
};
static const IRScheme s_tv_tcl[] = {
    { "tcl_tv1", "TCL/雷鸟电视 (方案 1)", IR_PROTO_NEC, 38000, 0x07,
      { 0x02, 0x0F, 0x01, 0x07, 0x0B, 0x12, 0x10, 0x60, 0x61, 0x65, 0x62, 0x68, 0x58, 0x79, 0x1A, U, U, U, U } },
    { "tcl_tv2", "TCL 电视通用 NEC (方案 2)", IR_PROTO_NEC, 38000, 0x00,
      { 0x45, 0x47, 0x46, 0x15, 0x07, 0x09, 0x19, 0x18, 0x52, 0x08, 0x5A, 0x1C, 0x42, 0x4A, 0x4A, U, U, U, U } },
};
static const IRScheme s_tv_skyworth[] = {
    { "sky_tv1", "创维/酷开 主流 (方案 1)", IR_PROTO_NEC, 38000, 0x0E,
      { 0x0C, 0x0D, 0x0B, 0x10, 0x11, 0x20, 0x21, 0x42, 0x43, 0x44, 0x45, 0x46, 0x48, 0x4A, 0x47, U, U, U, U } },
    { "sky_tv2", "创维 扩展 NEC (方案 2)", IR_PROTO_NEC_EXT, 38000, 0x7070,
      { 0x0C, 0x0D, 0x0B, 0x10, 0x11, 0x20, 0x21, 0x42, 0x43, 0x44, 0x45, 0x46, 0x48, 0x4A, 0x47, U, U, U, U } },
};
static const IRScheme s_tv_sony[] = {
    { "sony_1", "索尼 SIRC-12 主流 (方案 1)", IR_PROTO_SONY12, 40000, 0x01,
      { 0x15, 0x14, 0x25, 0x12, 0x13, 0x10, 0x11, 0x74, 0x75, 0x34, 0x33, 0x65, 0x63, 0x60, 0x60, U, U, U, U } },
    { "sony_2", "索尼 SIRC-15 (方案 2)", IR_PROTO_SONY15, 40000, 0x01,
      { 0x15, 0x14, 0x25, 0x12, 0x13, 0x10, 0x11, 0x74, 0x75, 0x34, 0x33, 0x65, 0x63, 0x60, 0x60, U, U, U, U } },
};
static const IRScheme s_tv_samsung[] = {
    { "sam_tv1", "三星电视 Samsung32 (方案 1)", IR_PROTO_SAMSUNG32, 38000, 0x07,
      { 0x02, 0x0F, 0x01, 0x07, 0x0B, 0x12, 0x10, 0x60, 0x61, 0x65, 0x62, 0x68, 0x58, 0x79, 0x1A, U, U, U, U } },
};
static const IRScheme s_tv_lg[] = {
    { "lg_tv1", "LG 电视 NEC (方案 1)", IR_PROTO_NEC, 38000, 0x04,
      { 0x08, 0x09, 0x0B, 0x02, 0x03, 0x00, 0x01, 0x40, 0x41, 0x07, 0x06, 0x44, 0x28, 0x7C, 0x43, U, U, U, U } },
};
static const IRScheme s_tv_philips[] = {
    { "phi_tv1", "飞利浦 RC5 (方案 1)", IR_PROTO_RC5, 36000, 0x00,
      { 0x0C, 0x0D, 0x38, 0x10, 0x11, 0x20, 0x21, 0x10, 0x11, 0x15, 0x16, 0x17, 0x0A, 0x0F, 0x12, U, U, U, U } },
};
static const IRScheme s_tv_panasonic[] = {
    { "pan_tv1", "松下电视 Kaseikyo (方案 1)", IR_PROTO_PANASONIC_TV, 37000, 0x0080,
      { 0x3D, 0x32, 0x05, 0x20, 0x21, 0x34, 0x35, 0x4A, 0x4B, 0x4E, 0x4F, 0x49, 0xD4, 0x4C, 0x4C, U, U, U, U } },
};
static const IRScheme s_tv_sharp[] = {
    { "shp_tv1", "夏普电视 Sharp15 (方案 1)", IR_PROTO_SHARP15, 38000, 0x01,
      { 0x16, 0x17, 0x13, 0x14, 0x15, 0x11, 0x12, 0x57, 0x20, 0xD7, 0xD8, 0x52, 0xE4, 0x10, 0x10, U, U, U, U } },
};
static const IRScheme s_tv_generic[] = {
    { "gen_tv1", "通用 NEC 0x00 (方案 1)", IR_PROTO_NEC, 38000, 0x00,
      { 0x45, 0x47, 0x46, 0x15, 0x07, 0x09, 0x19, 0x18, 0x52, 0x08, 0x5A, 0x1C, 0x42, 0x4A, 0x4A, U, U, U, U } },
    { "gen_tv2", "长虹/康佳/东芝 NEC (方案 2)", IR_PROTO_NEC, 38000, 0x40,
      { 0x12, 0x10, 0x0F, 0x1A, 0x1E, 0x1B, 0x1F, 0x19, 0x1D, 0x42, 0x40, 0x21, 0x43, 0x5B, 0x5B, U, U, U, U } },
};

static const IRScheme s_box_iptv[] = {
    { "box_cmcc", "中国移动/华为/中兴 IPTV (方案 1)", IR_PROTO_NEC, 38000, 0x00,
      { 0xDC, 0x9C, U, 0x95, 0xD6, 0x85, 0x86, 0xCA, 0xD2, 0x99, 0xC1, 0xCE, 0x9A, 0x88, 0x8D, U, U, U, U } },
    { "box_mi", "小米盒子 / 天猫魔盒 (方案 2)", IR_PROTO_NEC_EXT, 38000, 0x8604,
      { 0x08, 0x09, U, 0x15, 0x16, U, U, 0x11, 0x12, 0x13, 0x14, 0x10, 0x0E, 0x0D, 0x0F, U, U, U, U } },
    { "box_hk1", "通用安卓电视盒 (方案 3)", IR_PROTO_NEC, 38000, 0x00,
      { 0x40, 0x41, U, 0x18, 0x10, U, U, 0x0B, 0x0E, 0x10, 0x11, 0x0D, 0x42, 0x1A, 0x45, U, U, U, U } },
};

static const IRScheme s_fan_midea[] = {
    { "fan_mid1", "美的风扇 主流 (方案 1)", IR_PROTO_NEC, 38000, 0x00,
      { 0x01, U, U, U, U, U, U, U, U, U, U, U, U, U, U, 0x02, 0x04, 0x08, 0x10 } },
    { "fan_mid2", "美的/格力/艾美特 通用 (方案 2)", IR_PROTO_NEC, 38000, 0x80,
      { 0x12, U, U, U, U, U, U, U, U, U, U, U, U, U, U, 0x05, 0x06, 0x07, 0x08 } },
};

#define BRAND(id, nm, tags, cat, arr) { id, nm, tags, cat, arr, sizeof(arr)/sizeof((arr)[0]) }

static const IRBrand s_brands[] = {
    /* 空调 (20 个主流品牌) */
    BRAND("ac_tcl",       "TCL",        "tcl",                  IR_CAT_AC, s_ac_tcl),
    BRAND("ac_gree",      "格力",       "gree geli gl",         IR_CAT_AC, s_ac_gree),
    BRAND("ac_midea",     "美的",       "midea meidi md",       IR_CAT_AC, s_ac_midea),
    BRAND("ac_wahin",     "华凌",       "wahin hualing hl",     IR_CAT_AC, s_ac_midea),
    BRAND("ac_haier",     "海尔",       "haier he",             IR_CAT_AC, s_ac_haier),
    BRAND("ac_aux",       "奥克斯",     "aux aokesi aks",       IR_CAT_AC, s_ac_aux),
    BRAND("ac_xiaomi",    "小米 / 米家","xiaomi mijia mi",      IR_CAT_AC, s_ac_xiaomi),
    BRAND("ac_hisense",   "海信",       "hisense haixin hx",    IR_CAT_AC, s_ac_hisense),
    BRAND("ac_kelon",     "科龙",       "kelon kelong kl",      IR_CAT_AC, s_ac_hisense),
    BRAND("ac_daikin",    "大金",       "daikin dajin dj",      IR_CAT_AC, s_ac_daikin),
    BRAND("ac_mitsu",     "三菱",       "mitsubishi sanling sl",IR_CAT_AC, s_ac_mitsu),
    BRAND("ac_panasonic", "松下",       "panasonic songxia sx", IR_CAT_AC, s_ac_panasonic),
    BRAND("ac_chigo",     "志高",       "chigo zhigao zg",      IR_CAT_AC, s_ac_chigo),
    BRAND("ac_changhong", "长虹",       "changhong ch",         IR_CAT_AC, s_ac_chigo),
    BRAND("ac_samsung",   "三星",       "samsung sanxing",      IR_CAT_AC, s_ac_samsung),
    BRAND("ac_lg",        "LG",         "lg",                   IR_CAT_AC, s_ac_lg),
    BRAND("ac_sharp",     "夏普",       "sharp xiapu xp",       IR_CAT_AC, s_ac_sharp),
    BRAND("ac_toshiba",   "东芝",       "toshiba dongzhi dz",   IR_CAT_AC, s_ac_toshiba),
    BRAND("ac_galanz",    "格兰仕",     "galanz gelanshi gls",  IR_CAT_AC, s_ac_aux),
    BRAND("ac_whirlpool", "惠而浦",     "whirlpool huierpu",    IR_CAT_AC, s_ac_hisense),

    /* 电视 (12 个主流品牌) */
    BRAND("tv_xiaomi",    "小米电视",   "xiaomi mi tv",         IR_CAT_TV, s_tv_xiaomi),
    BRAND("tv_hisense",   "海信电视",   "hisense haixin tv",    IR_CAT_TV, s_tv_hisense),
    BRAND("tv_tcl",       "TCL / 雷鸟", "tcl ffalcon leiniao",  IR_CAT_TV, s_tv_tcl),
    BRAND("tv_skyworth",  "创维 / 酷开","skyworth coocaa",      IR_CAT_TV, s_tv_skyworth),
    BRAND("tv_sony",      "索尼",       "sony suoni",           IR_CAT_TV, s_tv_sony),
    BRAND("tv_samsung",   "三星",       "samsung sanxing",      IR_CAT_TV, s_tv_samsung),
    BRAND("tv_lg",        "LG",         "lg",                   IR_CAT_TV, s_tv_lg),
    BRAND("tv_philips",   "飞利浦",     "philips feilipu",      IR_CAT_TV, s_tv_philips),
    BRAND("tv_panasonic", "松下",       "panasonic songxia",    IR_CAT_TV, s_tv_panasonic),
    BRAND("tv_sharp",     "夏普",       "sharp xiapu",          IR_CAT_TV, s_tv_sharp),
    BRAND("tv_changhong", "长虹 / 康佳","changhong konka",      IR_CAT_TV, s_tv_generic),
    BRAND("tv_generic",   "通用电视",   "generic nec tv",       IR_CAT_TV, s_tv_generic),

    /* 机顶盒 / 投影仪 */
    BRAND("box_iptv",     "运营商 IPTV","iptv cmcc ctcc cucc",  IR_CAT_BOX, s_box_iptv),
    BRAND("box_xiaomi",   "小米盒子",   "xiaomi mibox",         IR_CAT_BOX, s_box_iptv),
    BRAND("box_android",  "安卓智能盒", "android tvbox hk1",    IR_CAT_BOX, s_box_iptv),

    /* 电风扇 */
    BRAND("fan_midea",    "美的风扇",   "midea fan",            IR_CAT_FAN, s_fan_midea),
    BRAND("fan_gree",     "格力风扇",   "gree fan",             IR_CAT_FAN, s_fan_midea),
    BRAND("fan_airmate",  "艾美特风扇", "airmate aimeite fan",  IR_CAT_FAN, s_fan_midea),
};

const IRBrand *
ir_get_brands(size_t *out_count)
{
    if (out_count) *out_count = sizeof(s_brands) / sizeof(s_brands[0]);
    return s_brands;
}

const IRScheme *
ir_find_scheme(const char *brand_id, const char *scheme_id, const IRBrand **out_brand)
{
    size_t n = sizeof(s_brands) / sizeof(s_brands[0]);
    for (size_t i = 0; i < n; i++) {
        if (strcmp(s_brands[i].brand_id, brand_id) == 0) {
            if (out_brand) *out_brand = &s_brands[i];
            for (size_t j = 0; j < s_brands[i].scheme_count; j++) {
                if (strcmp(s_brands[i].schemes[j].scheme_id, scheme_id) == 0)
                    return &s_brands[i].schemes[j];
            }
            return &s_brands[i].schemes[0];
        }
    }
    return NULL;
}
