#ifndef _CMI_WIFI_WPA_H_
#define _CMI_WIFI_WPA_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <string.h>

/* ---- Pure-C SHA-1 ---- */
static inline uint32_t wpa_rol32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void wpa_sha1_block(uint32_t s[5], const uint8_t b[64]) {
	uint32_t w[80];
	for (int i = 0; i < 16; ++i)
		w[i] = ((uint32_t)b[i*4] << 24) | ((uint32_t)b[i*4+1] << 16) | ((uint32_t)b[i*4+2] << 8) | b[i*4+3];
	for (int i = 16; i < 80; ++i)
		w[i] = wpa_rol32(w[i-3] ^ w[i-8] ^ w[i-14] ^ w[i-16], 1);
	uint32_t a = s[0], bb = s[1], c = s[2], d = s[3], e = s[4];
	for (int i = 0; i < 80; ++i) {
		uint32_t f, k;
		if (i < 20)      { f = (bb & c) | ((~bb) & d); k = 0x5A827999u; }
		else if (i < 40) { f = bb ^ c ^ d;             k = 0x6ED9EBA1u; }
		else if (i < 60) { f = (bb & c) | (bb & d) | (c & d); k = 0x8F1BBCDCu; }
		else             { f = bb ^ c ^ d;             k = 0xCA62C1D6u; }
		uint32_t t = wpa_rol32(a, 5) + f + e + k + w[i];
		e = d; d = c; c = wpa_rol32(bb, 30); bb = a; a = t;
	}
	s[0] += a; s[1] += bb; s[2] += c; s[3] += d; s[4] += e;
}

static void wpa_sha1(const uint8_t *d, size_t len, uint8_t out[20]) {
	uint32_t s[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
	size_t i = 0;
	while (i + 64 <= len) { wpa_sha1_block(s, d + i); i += 64; }
	uint8_t pad[128];
	memset(pad, 0, sizeof(pad));
	size_t rem = len - i;
	if (rem) memcpy(pad, d + i, rem);
	pad[rem] = 0x80;
	size_t tot = (rem < 56) ? 64 : 128;
	uint64_t bits = (uint64_t)len * 8ULL;
	for (int j = 0; j < 8; ++j) pad[tot - 1 - j] = (uint8_t)(bits >> (j * 8));
	wpa_sha1_block(s, pad);
	if (tot == 128) wpa_sha1_block(s, pad + 64);
	for (int j = 0; j < 5; ++j) {
		out[j*4]   = (uint8_t)(s[j] >> 24);
		out[j*4+1] = (uint8_t)(s[j] >> 16);
		out[j*4+2] = (uint8_t)(s[j] >> 8);
		out[j*4+3] = (uint8_t)(s[j]);
	}
}

static void wpa_hmac_sha1(const uint8_t *key, size_t klen, const uint8_t *d, size_t dlen, uint8_t out[20]) {
	uint8_t k[64], ipad[64], opad[84];
	memset(k, 0, 64);
	if (klen > 64) { wpa_sha1(key, klen, k); }
	else if (klen) { memcpy(k, key, klen); }
	for (int i = 0; i < 64; ++i) { ipad[i] = k[i] ^ 0x36; opad[i] = k[i] ^ 0x5c; }
	uint32_t s[5] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u };
	wpa_sha1_block(s, ipad);
	size_t i = 0;
	while (i + 64 <= dlen) { wpa_sha1_block(s, d + i); i += 64; }
	uint8_t pad[128]; memset(pad, 0, sizeof(pad));
	size_t rem = dlen - i;
	if (rem) memcpy(pad, d + i, rem);
	pad[rem] = 0x80;
	size_t tot = (rem < 56) ? 64 : 128;
	uint64_t bits = (uint64_t)(64 + dlen) * 8ULL;
	for (int j = 0; j < 8; ++j) pad[tot - 1 - j] = (uint8_t)(bits >> (j * 8));
	wpa_sha1_block(s, pad);
	if (tot == 128) wpa_sha1_block(s, pad + 64);
	for (int j = 0; j < 5; ++j) {
		opad[64 + j*4]   = (uint8_t)(s[j] >> 24);
		opad[64 + j*4+1] = (uint8_t)(s[j] >> 16);
		opad[64 + j*4+2] = (uint8_t)(s[j] >> 8);
		opad[64 + j*4+3] = (uint8_t)(s[j]);
	}
	wpa_sha1(opad, 84, out);
}

static void wpa_prf(const uint8_t *key, size_t klen, const char *label, const uint8_t *data, size_t dlen, uint8_t *out, size_t olen) {
	uint8_t buf[160], h[20];
	size_t ll = strlen(label);
	for (uint8_t ctr = 0; olen > 0; ++ctr) {
		memcpy(buf, label, ll);
		buf[ll] = 0;
		memcpy(buf + ll + 1, data, dlen);
		buf[ll + 1 + dlen] = ctr;
		wpa_hmac_sha1(key, klen, buf, ll + 2 + dlen, h);
		size_t take = olen < 20 ? olen : 20;
		memcpy(out, h, take);
		out += take; olen -= take;
	}
}

static void wpa_pbkdf2_pmk(const uint8_t *pass, size_t plen, const uint8_t *ssid, size_t slen, uint8_t pmk[32]) {
	uint8_t salt[36], u[20], f[20];
	if (slen > 32) slen = 32;
	memcpy(salt, ssid, slen);
	for (uint32_t blk = 1; blk <= 2; ++blk) {
		salt[slen] = 0; salt[slen+1] = 0; salt[slen+2] = 0; salt[slen+3] = (uint8_t)blk;
		wpa_hmac_sha1(pass, plen, salt, slen + 4, u);
		memcpy(f, u, 20);
		for (int it = 1; it < 4096; ++it) {
			wpa_hmac_sha1(pass, plen, u, 20, u);
			for (int j = 0; j < 20; ++j) f[j] ^= u[j];
		}
		if (blk == 1) memcpy(pmk, f, 20);
		else memcpy(pmk + 20, f, 12);
	}
}

/* ---- Pure-C AES-128 Decrypt + RFC 3394 Key Unwrap ---- */
static const uint8_t wpa_sbox[256] = {
	0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
	0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
	0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
	0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
	0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
	0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
	0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
	0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
	0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
	0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
	0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
	0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
	0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
	0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
	0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
	0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

static uint8_t wpa_xtime(uint8_t x) { return (uint8_t)((x << 1) ^ ((x & 0x80) ? 0x1b : 0)); }
static uint8_t wpa_mul(uint8_t a, uint8_t b) {
	uint8_t r = 0;
	for (int i = 0; i < 8; ++i) { if (b & 1) r ^= a; a = wpa_xtime(a); b >>= 1; }
	return r;
}

static void wpa_aes128_dec_block(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) {
	static const uint8_t rcon[10] = { 0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36 };
	uint8_t rk[176], isbox[256], s[16];
	for (int i = 0; i < 256; ++i) isbox[wpa_sbox[i]] = (uint8_t)i;
	memcpy(rk, key, 16);
	for (int i = 16; i < 176; i += 4) {
		uint8_t t[4] = { rk[i-4], rk[i-3], rk[i-2], rk[i-1] };
		if (i % 16 == 0) {
			uint8_t x = t[0];
			t[0] = wpa_sbox[t[1]] ^ rcon[i/16 - 1];
			t[1] = wpa_sbox[t[2]]; t[2] = wpa_sbox[t[3]]; t[3] = wpa_sbox[x];
		}
		for (int j = 0; j < 4; ++j) rk[i+j] = rk[i-16+j] ^ t[j];
	}
	memcpy(s, in, 16);
	for (int i = 0; i < 16; ++i) s[i] ^= rk[160 + i];
	for (int r = 9; r >= 0; --r) {
		uint8_t t;
		/* InvShiftRows */
		t = s[13]; s[13] = s[9]; s[9] = s[5]; s[5] = s[1]; s[1] = t;
		t = s[2]; s[2] = s[10]; s[10] = t; t = s[6]; s[6] = s[14]; s[14] = t;
		t = s[3]; s[3] = s[7]; s[7] = s[11]; s[11] = s[15]; s[15] = t;
		for (int i = 0; i < 16; ++i) s[i] = isbox[s[i]] ^ rk[r*16 + i];
		if (r > 0) {
			for (int c = 0; c < 4; ++c) {
				uint8_t *p = &s[c*4];
				uint8_t a0 = p[0], a1 = p[1], a2 = p[2], a3 = p[3];
				p[0] = wpa_mul(a0,0x0e)^wpa_mul(a1,0x0b)^wpa_mul(a2,0x0d)^wpa_mul(a3,0x09);
				p[1] = wpa_mul(a0,0x09)^wpa_mul(a1,0x0e)^wpa_mul(a2,0x0b)^wpa_mul(a3,0x0d);
				p[2] = wpa_mul(a0,0x0d)^wpa_mul(a1,0x09)^wpa_mul(a2,0x0e)^wpa_mul(a3,0x0b);
				p[3] = wpa_mul(a0,0x0b)^wpa_mul(a1,0x0d)^wpa_mul(a2,0x09)^wpa_mul(a3,0x0e);
			}
		}
	}
	memcpy(out, s, 16);
}

static bool wpa_aes_unwrap(const uint8_t kek[16], const uint8_t *in, size_t len, uint8_t *out) {
	if (len < 16 || (len % 8) != 0) return false;
	size_t n = (len / 8) - 1;
	uint8_t a[8], b[16];
	memcpy(a, in, 8);
	memcpy(out, in + 8, n * 8);
	for (int j = 5; j >= 0; --j) {
		for (size_t i = n; i >= 1; --i) {
			uint64_t t = (uint64_t)n * (uint64_t)j + (uint64_t)i;
			memcpy(b, a, 8);
			b[7] ^= (uint8_t)t; b[6] ^= (uint8_t)(t >> 8);
			b[5] ^= (uint8_t)(t >> 16); b[4] ^= (uint8_t)(t >> 24);
			memcpy(b + 8, out + (i - 1) * 8, 8);
			wpa_aes128_dec_block(kek, b, b);
			memcpy(a, b, 8);
			memcpy(out + (i - 1) * 8, b + 8, 8);
		}
	}
	for (int i = 0; i < 8; ++i) if (a[i] != 0xa6) return false;
	return true;
}

#endif
