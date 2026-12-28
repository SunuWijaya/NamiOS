/* SHA-1, SHA-256 and SHA-384 in one call each, HMAC-SHA-256 and AES-256-CTR, with no library behind them. */
#ifndef NAMITOOL_SHA_H
#define NAMITOOL_SHA_H

#include <stdint.h>
#include <string.h>

static inline uint32_t sha_be32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline uint64_t sha_be64(const uint8_t *p) { return (uint64_t)sha_be32(p) << 32 | sha_be32(p + 4); }
static inline void sha_put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
#define SHA_ROR(x, n) ((x) >> (n) | (x) << (sizeof(x) * 8 - (n)))

/* ---- SHA-256 ---- */

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

struct sha256 {
	uint32_t h[8];
	uint64_t len;
	uint8_t buf[64];
	size_t fill;
};

static __attribute__((unused)) void
sha256_blocks(uint32_t h[8], const uint8_t *p, size_t n)
{
	uint32_t w[64];

	for (; n; n--, p += 64) {
		uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], i = h[7];

		for (int t = 0; t < 16; t++)
			w[t] = sha_be32(p + 4 * t);
		for (int t = 16; t < 64; t++) {
			uint32_t x = w[t - 15], y = w[t - 2];

			w[t] = w[t - 16] + (SHA_ROR(x, 7) ^ SHA_ROR(x, 18) ^ x >> 3) + w[t - 7] +
			    (SHA_ROR(y, 17) ^ SHA_ROR(y, 19) ^ y >> 10);
		}
		for (int t = 0; t < 64; t++) {
			uint32_t t1 = i + (SHA_ROR(e, 6) ^ SHA_ROR(e, 11) ^ SHA_ROR(e, 25)) + ((e & f) ^ (~e & g)) + sha256_k[t] + w[t];
			uint32_t t2 = (SHA_ROR(a, 2) ^ SHA_ROR(a, 13) ^ SHA_ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));

			i = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
		}
		h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += i;
	}
}

static __attribute__((unused)) void
sha256_init(struct sha256 *s)
{
	static const uint32_t iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

	memcpy(s->h, iv, sizeof(iv));
	s->len = 0;
	s->fill = 0;
}

static __attribute__((unused)) void
sha256_add(struct sha256 *s, const void *data, size_t n)
{
	const uint8_t *p = data;

	s->len += n;
	if (s->fill) {
		size_t k = 64 - s->fill < n ? 64 - s->fill : n;

		memcpy(s->buf + s->fill, p, k);
		s->fill += k;
		p += k;
		n -= k;
		if (s->fill < 64)
			return;
		sha256_blocks(s->h, s->buf, 1);
		s->fill = 0;
	}
	sha256_blocks(s->h, p, n / 64);
	p += n / 64 * 64;
	n %= 64;
	memcpy(s->buf, p, n);
	s->fill = n;
}

static __attribute__((unused)) void
sha256_end(struct sha256 *s, uint8_t out[32])
{
	uint64_t bits = s->len * 8;
	uint8_t pad[72] = { 0x80 };
	size_t n = (s->fill < 56 ? 56 : 120) - s->fill;

	sha_put32(pad + n, (uint32_t)(bits >> 32));
	sha_put32(pad + n + 4, (uint32_t)bits);
	sha256_add(s, pad, n + 8);
	for (int i = 0; i < 8; i++)
		sha_put32(out + 4 * i, s->h[i]);
}

static __attribute__((unused)) void
sha256(const void *d, size_t n, uint8_t out[32])
{
	struct sha256 s;

	sha256_init(&s);
	sha256_add(&s, d, n);
	sha256_end(&s, out);
}

struct hmac { struct sha256 in, out; };

static __attribute__((unused)) void
hmac_init(struct hmac *h, const uint8_t *key, size_t n) /* n <= 64 */
{
	uint8_t pad[64];

	memset(pad, 0x36, 64);
	for (size_t i = 0; i < n; i++)
		pad[i] ^= key[i];
	sha256_init(&h->in);
	sha256_add(&h->in, pad, 64);
	for (int i = 0; i < 64; i++)
		pad[i] ^= 0x36 ^ 0x5c;
	sha256_init(&h->out);
	sha256_add(&h->out, pad, 64);
}

static __attribute__((unused)) void
hmac_end(struct hmac *h, uint8_t out[32])
{
	sha256_end(&h->in, out);
	sha256_add(&h->out, out, 32);
	sha256_end(&h->out, out);
}

/* ---- SHA-1, SHA-384 (code signatures only) ---- */

static __attribute__((unused)) void
sha1(const uint8_t *d, size_t n, uint8_t out[20])
{
	uint32_t h[5] = { 0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0 }, w[80];
	size_t total = (n + 9 + 63) / 64;

	for (size_t b = 0; b < total; b++) {
		uint8_t blk[64] = { 0 };
		size_t at = b * 64;
		const uint8_t *p = blk;

		if (at + 64 <= n) {
			p = d + at;
		} else {
			if (at < n)
				memcpy(blk, d + at, n - at);
			if (at <= n)
				blk[n - at] = 0x80;
			if (b == total - 1) {
				sha_put32(blk + 56, (uint32_t)((uint64_t)n >> 29));
				sha_put32(blk + 60, (uint32_t)(n << 3));
			}
		}
		for (int t = 0; t < 16; t++)
			w[t] = sha_be32(p + 4 * t);
		for (int t = 16; t < 80; t++) {
			uint32_t x = w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16];
			w[t] = SHA_ROR(x, 31);
		}
		uint32_t a = h[0], bb = h[1], c = h[2], dd = h[3], e = h[4];
		for (int t = 0; t < 80; t++) {
			uint32_t f = t < 20 ? ((bb & c) | (~bb & dd)) + 0x5a827999 : t < 40 ? (bb ^ c ^ dd) + 0x6ed9eba1 :
			    t < 60 ? ((bb & c) | (bb & dd) | (c & dd)) + 0x8f1bbcdc : (bb ^ c ^ dd) + 0xca62c1d6;
			uint32_t x = SHA_ROR(a, 27) + f + e + w[t];

			e = dd; dd = c; c = SHA_ROR(bb, 2); bb = a; a = x;
		}
		h[0] += a; h[1] += bb; h[2] += c; h[3] += dd; h[4] += e;
	}
	for (int i = 0; i < 5; i++)
		sha_put32(out + 4 * i, h[i]);
}

static const uint64_t sha512_k[80] = {
	0x428a2f98d728ae22, 0x7137449123ef65cd, 0xb5c0fbcfec4d3b2f, 0xe9b5dba58189dbbc, 0x3956c25bf348b538,
	0x59f111f1b605d019, 0x923f82a4af194f9b, 0xab1c5ed5da6d8118, 0xd807aa98a3030242, 0x12835b0145706fbe,
	0x243185be4ee4b28c, 0x550c7dc3d5ffb4e2, 0x72be5d74f27b896f, 0x80deb1fe3b1696b1, 0x9bdc06a725c71235,
	0xc19bf174cf692694, 0xe49b69c19ef14ad2, 0xefbe4786384f25e3, 0x0fc19dc68b8cd5b5, 0x240ca1cc77ac9c65,
	0x2de92c6f592b0275, 0x4a7484aa6ea6e483, 0x5cb0a9dcbd41fbd4, 0x76f988da831153b5, 0x983e5152ee66dfab,
	0xa831c66d2db43210, 0xb00327c898fb213f, 0xbf597fc7beef0ee4, 0xc6e00bf33da88fc2, 0xd5a79147930aa725,
	0x06ca6351e003826f, 0x142929670a0e6e70, 0x27b70a8546d22ffc, 0x2e1b21385c26c926, 0x4d2c6dfc5ac42aed,
	0x53380d139d95b3df, 0x650a73548baf63de, 0x766a0abb3c77b2a8, 0x81c2c92e47edaee6, 0x92722c851482353b,
	0xa2bfe8a14cf10364, 0xa81a664bbc423001, 0xc24b8b70d0f89791, 0xc76c51a30654be30, 0xd192e819d6ef5218,
	0xd69906245565a910, 0xf40e35855771202a, 0x106aa07032bbd1b8, 0x19a4c116b8d2d0c8, 0x1e376c085141ab53,
	0x2748774cdf8eeb99, 0x34b0bcb5e19b48a8, 0x391c0cb3c5c95a63, 0x4ed8aa4ae3418acb, 0x5b9cca4f7763e373,
	0x682e6ff3d6b2b8a3, 0x748f82ee5defb2fc, 0x78a5636f43172f60, 0x84c87814a1f0ab72, 0x8cc702081a6439ec,
	0x90befffa23631e28, 0xa4506cebde82bde9, 0xbef9a3f7b2c67915, 0xc67178f2e372532b, 0xca273eceea26619c,
	0xd186b8c721c0c207, 0xeada7dd6cde0eb1e, 0xf57d4f7fee6ed178, 0x06f067aa72176fba, 0x0a637dc5a2c898a6,
	0x113f9804bef90dae, 0x1b710b35131c471b, 0x28db77f523047d84, 0x32caab7b40c72493, 0x3c9ebe0a15c9bebc,
	0x431d67c49c100d4c, 0x4cc5d4becb3e42b6, 0x597f299cfc657e2a, 0x5fcb6fab3ad6faec, 0x6c44198c4a475817,
};

static __attribute__((unused)) void
sha384(const uint8_t *d, size_t n, uint8_t out[48])
{
	uint64_t h[8] = { 0xcbbb9d5dc1059ed8, 0x629a292a367cd507, 0x9159015a3070dd17, 0x152fecd8f70e5939,
		0x67332667ffc00b31, 0x8eb44a8768581511, 0xdb0c2e0d64f98fa7, 0x47b5481dbefa4fa4 }, w[80];
	size_t total = (n + 17 + 127) / 128;

	for (size_t b = 0; b < total; b++) {
		uint8_t blk[128] = { 0 };
		size_t at = b * 128;
		const uint8_t *p = blk;

		if (at + 128 <= n) {
			p = d + at;
		} else {
			if (at < n)
				memcpy(blk, d + at, n - at);
			if (at <= n)
				blk[n - at] = 0x80;
			if (b == total - 1) {
				sha_put32(blk + 120, (uint32_t)((uint64_t)n >> 29));
				sha_put32(blk + 124, (uint32_t)(n << 3));
			}
		}
		for (int t = 0; t < 16; t++)
			w[t] = sha_be64(p + 8 * t);
		for (int t = 16; t < 80; t++) {
			uint64_t x = w[t - 15], y = w[t - 2];
			w[t] = w[t - 16] + (SHA_ROR(x, 1) ^ SHA_ROR(x, 8) ^ x >> 7) + w[t - 7] +
			    (SHA_ROR(y, 19) ^ SHA_ROR(y, 61) ^ y >> 6);
		}
		uint64_t v[8];
		memcpy(v, h, sizeof(v));
		for (int t = 0; t < 80; t++) {
			uint64_t t1 = v[7] + (SHA_ROR(v[4], 14) ^ SHA_ROR(v[4], 18) ^ SHA_ROR(v[4], 41)) +
			    ((v[4] & v[5]) ^ (~v[4] & v[6])) + sha512_k[t] + w[t];
			uint64_t t2 = (SHA_ROR(v[0], 28) ^ SHA_ROR(v[0], 34) ^ SHA_ROR(v[0], 39)) +
			    ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));

			memmove(v + 1, v, 7 * sizeof(v[0]));
			v[4] += t1;
			v[0] = t1 + t2;
		}
		for (int i = 0; i < 8; i++)
			h[i] += v[i];
	}
	for (int i = 0; i < 6; i++) {
		sha_put32(out + 8 * i, (uint32_t)(h[i] >> 32));
		sha_put32(out + 8 * i + 4, (uint32_t)h[i]);
	}
}

/* ---- AES-256 in counter mode ---- */

static uint8_t aes_sbox[256];
static uint32_t aes_t[4][256];

static __attribute__((unused)) void
aes_tables(void) /* once, before any thread */
{
	uint8_t p = 1, q = 1;

	do {
		p = (uint8_t)(p ^ (p << 1) ^ (p & 0x80 ? 0x1b : 0));
		q ^= (uint8_t)(q << 1);
		q ^= (uint8_t)(q << 2);
		q ^= (uint8_t)(q << 4);
		if (q & 0x80)
			q ^= 0x09;
#define AES_ROL8(x, s) ((uint8_t)((x) << (s) | (x) >> (8 - (s))))
		aes_sbox[p] = (uint8_t)(q ^ AES_ROL8(q, 1) ^ AES_ROL8(q, 2) ^ AES_ROL8(q, 3) ^ AES_ROL8(q, 4) ^ 0x63);
	} while (p != 1);
	aes_sbox[0] = 0x63;
	for (int i = 0; i < 256; i++) {
		uint8_t s = aes_sbox[i], x = (uint8_t)(s << 1 ^ (s & 0x80 ? 0x1b : 0));
		uint32_t v = (uint32_t)x << 24 | (uint32_t)s << 16 | (uint32_t)s << 8 | (uint8_t)(x ^ s);

		aes_t[0][i] = v;
		aes_t[1][i] = SHA_ROR(v, 8);
		aes_t[2][i] = SHA_ROR(v, 16);
		aes_t[3][i] = SHA_ROR(v, 24);
	}
}

static uint32_t
aes_subw(uint32_t w)
{
	return (uint32_t)aes_sbox[w >> 24] << 24 | (uint32_t)aes_sbox[w >> 16 & 255] << 16 |
	    (uint32_t)aes_sbox[w >> 8 & 255] << 8 | aes_sbox[w & 255];
}

static __attribute__((unused)) void
aes256_key(uint32_t rk[60], const uint8_t key[32])
{
	uint32_t rcon = 1;

	for (int i = 0; i < 8; i++)
		rk[i] = sha_be32(key + 4 * i);
	for (int i = 8; i < 60; i++) {
		uint32_t t = rk[i - 1];

		if (i % 8 == 0) {
			t = aes_subw(t << 8 | t >> 24) ^ rcon << 24;
			rcon <<= 1;
		} else if (i % 8 == 4) {
			t = aes_subw(t);
		}
		rk[i] = rk[i - 8] ^ t;
	}
}

static __attribute__((unused)) void
aes256_block(const uint32_t rk[60], const uint32_t in[4], uint32_t out[4])
{
	uint32_t s[4], t[4];

	for (int i = 0; i < 4; i++)
		s[i] = in[i] ^ rk[i];
	for (int r = 1; r < 14; r++) {
		for (int i = 0; i < 4; i++)
			t[i] = aes_t[0][s[i] >> 24] ^ aes_t[1][s[(i + 1) & 3] >> 16 & 255] ^
			    aes_t[2][s[(i + 2) & 3] >> 8 & 255] ^ aes_t[3][s[(i + 3) & 3] & 255] ^ rk[4 * r + i];
		memcpy(s, t, sizeof(s));
	}
	for (int i = 0; i < 4; i++)
		out[i] = ((uint32_t)aes_sbox[s[i] >> 24] << 24 | (uint32_t)aes_sbox[s[(i + 1) & 3] >> 16 & 255] << 16 |
		    (uint32_t)aes_sbox[s[(i + 2) & 3] >> 8 & 255] << 8 | aes_sbox[s[(i + 3) & 3] & 255]) ^ rk[56 + i];
}

static __attribute__((unused)) void
aes256_ctr(const uint8_t key[32], const uint8_t iv[16], uint8_t *d, size_t n)
{
	uint32_t rk[60], ctr[4], ks[4];

	aes256_key(rk, key);
	for (int i = 0; i < 4; i++)
		ctr[i] = sha_be32(iv + 4 * i);
	for (size_t at = 0; at < n; at += 16) {
		uint8_t k[16];
		size_t m = n - at < 16 ? n - at : 16;

		aes256_block(rk, ctr, ks);
		for (int i = 0; i < 4; i++)
			sha_put32(k + 4 * i, ks[i]);
		if (m == 16) {
			uint64_t a[2], b[2];

			memcpy(a, d + at, 16);
			memcpy(b, k, 16);
			a[0] ^= b[0];
			a[1] ^= b[1];
			memcpy(d + at, a, 16);
		} else {
			for (size_t i = 0; i < m; i++)
				d[at + i] ^= k[i];
		}
		for (int i = 3; i >= 0 && ++ctr[i] == 0; i--)
			;
	}
}

#endif
